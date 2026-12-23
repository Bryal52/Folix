#include "SizeIndex.h"

#include "Log.h"
#include "SecureStore.h"

#include <QFile>
#include <QTimer>
#include <QSet>
#include <QDateTime>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QStorageInfo>
#include <QThreadPool>
#include <QtConcurrent>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#ifdef Q_OS_MACOS
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#endif

namespace {

constexpr quint32 kFormatVersion = 3;   // 3: + FSEvents id of the scan
constexpr qsizetype kMaxCatchUpFolders = 50000;

QString normalize(const QString& path)
{
    QString p = path;
    while (p.size() > 1 && p.endsWith(QLatin1Char('/')))
        p.chop(1);
    return p;
}

bool isUnder(const QString& path, const QString& dir)
{
    if (dir == QLatin1String("/"))
        return path.size() > 1 && path.startsWith(QLatin1Char('/'));
    return path.startsWith(dir) && path.size() > dir.size() && path[dir.size()] == QLatin1Char('/');
}

bool within(const QString& path, const QString& root)
{
    return path == root || isUnder(path, root);
}

QString cacheName(const QString& key)
{
    return QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex())
        + QStringLiteral(".bin");
}

struct Snapshot {
    bool ok = false;
    QDateTime at;
    quint64 eventId = 0;   // where the system's change journal stood when the sizes were taken
    SizeMap sizes;
};

Snapshot loadCache(const QString& key)
{
    Snapshot s;
    const QByteArray packed = SecureStore::load(cacheName(key));
    if (packed.isEmpty())
        return s;
    const QByteArray data = qUncompress(packed);
    if (data.isEmpty())
        return s;
    QDataStream in(data);
    in.setVersion(QDataStream::Qt_6_0);
    quint32 version = 0;
    QString storedKey;
    qint64 atMs = 0;
    quint32 count = 0;
    in >> version >> storedKey >> atMs >> s.eventId >> count;   // then the map, as QHash writes itself
    if (in.status() == QDataStream::Ok && version == kFormatVersion && qint64(count) * 12 <= data.size()) {
        s.sizes.reserve(count);
        for (quint32 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
            QString path;
            qint64 size = 0;
            in >> path >> size;
            s.sizes.insert(std::move(path), size);
        }
    }
    if (in.status() != QDataStream::Ok || version != kFormatVersion || storedKey != key)
        return s;
    s.at = QDateTime::fromMSecsSinceEpoch(atMs);
    if (s.at.secsTo(QDateTime::currentDateTime()) >= SizeIndex::kTtlSecs) {
        SecureStore::remove(cacheName(key));
        return s;
    }
    s.ok = true;
    return s;
}

void writeCache(const QString& key, const QByteArray& packed)
{
    SecureStore::save(cacheName(key), qCompress(packed, 1));   // level 6: three times the work, a little smaller
}

QByteArray packCache(const QString& key, const QDateTime& at, quint64 eventId, const SizeMap& sizes)
{
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_0);
    out << kFormatVersion << key << at.toMSecsSinceEpoch() << eventId << sizes;
    return data;
}

// Without decrypting: a cache file not written for a day is certainly older than a day.
void purgeExpired()
{
    const QDir dir(SecureStore::directory());
    const QDateTime limit = QDateTime::currentDateTime().addSecs(-SizeIndex::kTtlSecs);
    for (const QFileInfo& fi : dir.entryInfoList({QStringLiteral("*.bin")}, QDir::Files)) {
        if (fi.lastModified() < limit)
            QFile::remove(fi.absoluteFilePath());
    }
}

struct ScanResult {
    bool ok = false;
    QString error;
    SizeMap sizes;
};

// What changed in the sizes: only these entries are touched, the other hundreds of thousands stay.
struct Patch {
    bool ok = false;
    SizeMap set;           // new or different totals
    QStringList remove;    // folders that are gone
    quint64 eventId = 0;
};

// Folders to read again, each with the subfolders that need a scan of their own.
struct Changes {
    QHash<QString, QSet<QString>> dirs;
    QSet<QString> deep;    // to be scanned with everything inside
};

// Reads the changed folders again and works out every total that follows from them. The saved sizes
// are gone through once (twice if something was deleted), however many folders changed.
Patch computePatch(const BackendPtr& b, const QString& root, const SizeMap& sizes, const Changes& changes,
                   const std::atomic_bool* cancel)
{
    Patch patch;
    auto cancelled = [cancel] { return cancel && *cancel; };

    struct Item {
        QString dir;
        int depth = 0;
        bool deep = false;
        bool read = false;
        qint64 own = 0;
        QStringList subfolders;
        QStringList known;   // children in the saved sizes
    };
    std::vector<Item> items;
    auto add = [&](const QString& dir, bool deep) {
        if (sizes.contains(dir) && within(dir, root) && !b->skipInScan(dir))   // a new folder comes with its parent
            items.push_back({dir, dir == QLatin1String("/") ? 0 : int(dir.count(QLatin1Char('/'))), deep, false, 0, {}, {}});
    };
    for (auto it = changes.dirs.cbegin(); it != changes.dirs.cend(); ++it) {
        if (!changes.deep.contains(it.key()))
            add(it.key(), false);
    }
    for (const QString& dir : changes.deep)
        add(dir, true);
    if (items.empty()) {
        patch.ok = true;
        return patch;
    }
    // Deepest first, so a parent is added up after its changed children.
    std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) { return x.depth > y.depth; });

    std::atomic<size_t> next{0};
    auto reader = [&] {
        for (size_t i = next++; i < items.size() && !cancelled(); i = next++) {
            if (items[i].deep)
                continue;
            try {
                b->readFolder(items[i].dir, &items[i].own, &items[i].subfolders);
                items[i].read = true;
            } catch (const FsError&) {
                // deleted meanwhile (its parent notices) or unreadable now: keep what was known
            }
        }
    };
    std::vector<std::thread> threads;
    for (int t = 1; b->isLocal() && t < qMin<int>(6, int(items.size())); ++t)
        threads.emplace_back(reader);
    reader();
    for (std::thread& t : threads)
        t.join();
    if (cancelled())
        return patch;

    // One pass over everything known: which folders lie directly in the changed ones?
    {
        QHash<QStringView, Item*> byDir;
        std::vector<char> lengths;   // most folders are ruled out by the length of their parent's path
        for (Item& i : items) {
            byDir.insert(i.dir, &i);
            if (size_t(i.dir.size()) >= lengths.size())
                lengths.resize(size_t(i.dir.size()) + 1, 0);
            lengths[size_t(i.dir.size())] = 1;
        }
        for (auto it = sizes.cbegin(); it != sizes.cend(); ++it) {
            const qsizetype slash = it.key().lastIndexOf(QLatin1Char('/'));
            const qsizetype length = slash == 0 ? 1 : slash;
            if (length < 1 || size_t(length) >= lengths.size() || !lengths[size_t(length)] || it.key().size() <= 1)
                continue;
            if (const auto at = byDir.constFind(QStringView(it.key()).left(length)); at != byDir.cend())
                (*at)->known << it.key();
        }
    }

    QSet<QString> replaced;   // everything known below these is out of date
    auto known = [&](const QString& dir) {
        const auto it = patch.set.constFind(dir);
        return it != patch.set.cend() ? *it : sizes.value(dir, -1);
    };
    for (const Item& item : items) {
        if (cancelled())
            return patch;
        if (!item.deep && !item.read)
            continue;
        const qint64 old = known(item.dir);
        qint64 total = item.own;
        try {
            if (item.deep) {
                const SizeMap sub = b->scanTree(item.dir, cancel, nullptr);
                for (const QString& c : item.known)
                    replaced.insert(c);
                patch.set.insert(sub);
                total = sub.value(item.dir);
            } else {
                const QSet<QString> again = changes.dirs.value(item.dir);
                QSet<QString> present;
                for (const QString& name : item.subfolders) {
                    const QString child = joinPath(item.dir, name);
                    if (b->skipInScan(child))
                        continue;
                    present.insert(child);
                    const qint64 size = again.contains(name) ? -1 : known(child);
                    if (size >= 0) {
                        total += size;
                        continue;
                    }
                    const SizeMap sub = b->scanTree(child, cancel, nullptr);
                    if (sizes.contains(child))
                        replaced.insert(child);
                    patch.set.insert(sub);
                    total += sub.value(child);
                }
                for (const QString& c : item.known) {
                    if (!present.contains(c))
                        replaced.insert(c);
                }
            }
        } catch (const Cancelled&) {
            return patch;
        } catch (const FsError&) {
            continue;   // unreadable now: keep what was known
        }
        if (total == old)
            continue;
        patch.set.insert(item.dir, total);
        for (QString p = item.dir; p != root && p != QLatin1String("/");) {
            p = parentPath(p);
            if (const qint64 before = known(p); before >= 0)
                patch.set.insert(p, before + total - old);
        }
    }
    if (!replaced.isEmpty()) {
        for (auto it = sizes.cbegin(); it != sizes.cend(); ++it) {
            for (QString p = it.key(); p.size() >= root.size() && p.size() > 1; p = parentPath(p)) {
                if (replaced.contains(p)) {
                    patch.remove << it.key();
                    break;
                }
            }
        }
        // Scanned again just now: these are not gone.
        patch.remove.removeIf([&](const QString& p) { return patch.set.contains(p); });
    }
    patch.ok = true;
    return patch;
}

void applyPatch(SizeMap& sizes, const Patch& patch)
{
    for (const QString& p : patch.remove)
        sizes.remove(p);
    sizes.insert(patch.set);
}

// Giving back the memory of hundreds of thousands of paths takes a while: not in the interface.
void discard(SizeMap&& old)
{
    if (old.size() > 1000)
        QThreadPool::globalInstance()->start([gone = std::move(old)]() mutable { gone = {}; });
}

#ifdef Q_OS_MACOS
// The Data volume is reached through firmlinks: "/System/Volumes/Data/Users/x" is "/Users/x".
QString firmlinked(const QString& path)
{
    static const QString data = QStringLiteral("/System/Volumes/Data");
    if (path == data)
        return QStringLiteral("/");
    if (path.startsWith(data + QLatin1Char('/')))
        return path.mid(data.size());
    return path;
}

quint64 currentEventId()
{
    return FSEventsGetCurrentEventId();
}

// Changes the system recorded under a root since an event id.
struct History {
    std::mutex mutex;
    std::condition_variable wake;
    bool done = false;
    bool lost = false;        // the journal cannot tell everything: a full scan is needed
    QSet<QString> dirs;       // folders whose own list changed
    QSet<QString> deep;       // folders to read again with everything inside
};

void historyCallback(ConstFSEventStreamRef, void* info, size_t count, void* paths,
                     const FSEventStreamEventFlags flags[], const FSEventStreamEventId[])
{
    auto* h = static_cast<History*>(info);
    auto** list = static_cast<char**>(paths);
    std::lock_guard<std::mutex> lock(h->mutex);
    for (size_t i = 0; i < count; ++i) {
        const FSEventStreamEventFlags f = flags[i];
        if (f & kFSEventStreamEventFlagHistoryDone) {
            h->done = true;
            continue;
        }
        if (f & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped
                 | kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) {
            h->lost = true;
            continue;
        }
        const QString p = normalize(firmlinked(QFile::decodeName(list[i])));
        if (f & kFSEventStreamEventFlagMustScanSubDirs)
            h->deep.insert(p);
        else
            h->dirs.insert(p);
    }
    h->wake.notify_all();
}

// Replays the change journal on top of saved sizes: only changed folders are read again (new
// subfolders are scanned whole), totals are corrected up to the root. Not ok = do a full scan.
Patch replayChanges(const BackendPtr& b, const QString& root, quint64 since, const SizeMap& sizes,
                    const std::shared_ptr<std::atomic_bool>& cancel)
{
    Patch r;
    r.eventId = currentEventId();

    History h;
    CFStringRef cfRoot = root.toCFString();
    CFArrayRef paths = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&cfRoot), 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context{0, &h, nullptr, nullptr, nullptr};
    FSEventStreamRef stream = FSEventStreamCreate(nullptr, historyCallback, &context, paths, since, 0.0,
                                                  kFSEventStreamCreateFlagNone);
    CFRelease(paths);
    CFRelease(cfRoot);
    if (!stream)
        return r;
    dispatch_queue_t queue = dispatch_queue_create("folix.history", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, queue);
    FSEventStreamStart(stream);
    {
        std::unique_lock<std::mutex> lock(h.mutex);
        h.wake.wait_for(lock, std::chrono::seconds(20), [&] { return h.done || h.lost; });
    }
    FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
    dispatch_release(queue);

    QSet<QString> dirs, deep;
    {
        std::lock_guard<std::mutex> lock(h.mutex);
        if (!h.done || h.lost)
            return r;
        dirs = h.dirs;
        deep = h.deep;
    }
    if (dirs.size() + deep.size() > kMaxCatchUpFolders)
        return r;
    Changes changes;
    for (const QString& p : std::as_const(dirs))
        changes.dirs.insert(p, {});
    changes.deep = deep;
    Patch patch = computePatch(b, root, sizes, changes, cancel.get());
    patch.eventId = r.eventId;
    return patch;
}
#endif

#ifdef Q_OS_MACOS
void fsCallback(ConstFSEventStreamRef, void*, size_t count, void* paths, const FSEventStreamEventFlags* flags,
                const FSEventStreamEventId*)
{
    auto** list = static_cast<char**>(paths);
    QStringList dirs, deep;
    for (size_t i = 0; i < count; ++i) {
        if (flags[i] & kFSEventStreamEventFlagHistoryDone)
            continue;
        // On a busy disk the system merges its messages: "anything below this folder may have changed".
        ((flags[i] & kFSEventStreamEventFlagMustScanSubDirs) ? deep : dirs)
            << normalize(firmlinked(QFile::decodeName(list[i])));
    }
    // Runs on a private queue; hand the folders over to the GUI thread.
    QMetaObject::invokeMethod(&SizeIndex::instance(), [dirs, deep] { SizeIndex::instance().onFsEvents(dirs, deep); },
                              Qt::QueuedConnection);
}
#endif

} // namespace

struct SizeIndex::Device {
    QString key;
    QString backendId;
    QString root;
    BackendPtr backend;
    SizeMap sizes;
    QDateTime scannedAt;
    QString error;
    bool scanning = false;
    bool diskTried = false;
    bool sessionScanned = false;
    bool refreshing = false;
    QList<Job> running;       // what the refresh under way is reading
    bool outdated = false;    // a folder was renamed meanwhile: read those again under the new name
    bool saving = false;      // the sizes are being written: changing them now would copy them all
    bool saveQueued = false;
    bool catchingUp = false;
    quint64 eventId = 0;      // change-journal position of the data (macOS)
    QList<Job> pending;
    void* stream = nullptr;   // FSEventStreamRef on the Mac
    std::shared_ptr<std::atomic<qint64>> files = std::make_shared<std::atomic<qint64>>(0);
    std::shared_ptr<std::atomic_bool> cancel = std::make_shared<std::atomic_bool>(false);
};

SizeIndex& SizeIndex::instance()
{
    static SizeIndex* index = new SizeIndex;   // lives until exit; scans are cancelled in shutdown()
    return *index;
}

SizeIndex::SizeIndex()
{
    m_pool = new QThreadPool;   // never deleted: quitting must not wait for a scan
    m_pool->setMaxThreadCount(4);
    m_writer = new QThreadPool;
    m_writer->setMaxThreadCount(1);   // one after another: the newest sizes stay
    m_pool->start(purgeExpired);

    m_progressTimer.setInterval(400);
    connect(&m_progressTimer, &QTimer::timeout, this, [this] {
        bool any = false;
        for (const auto& d : std::as_const(m_devices)) {
            if (d->scanning) {
                any = true;
                emit progress(d->backendId);
            }
        }
        if (!any)
            m_progressTimer.stop();
    });

    m_fsTimer.setSingleShot(true);
    m_fsTimer.setInterval(1500);
    connect(&m_fsTimer, &QTimer::timeout, this, &SizeIndex::flushFsEvents);
}

QString SizeIndex::localRootFor(const QString& path)
{
    const QString home = QDir::homePath();
    if (within(path, home))
        return home;
#ifdef Q_OS_WIN
    // Program Files and whole non-system drives (USB sticks, external and second disks).
    const QString programs = QDir::fromNativeSeparators(qEnvironmentVariable("ProgramFiles"));
    if (!programs.isEmpty() && within(path, programs))
        return programs;
    if (path.size() >= 2 && path[1] == QLatin1Char(':')) {
        const QString drive = path.left(2).toUpper();
        if (drive != qEnvironmentVariable("SystemDrive", QStringLiteral("C:")).toUpper())
            return drive;
    }
    return {};
#else
    if (within(path, QStringLiteral("/Applications")))
        return QStringLiteral("/Applications");
    if (!path.startsWith(QLatin1String("/Volumes/")))
        return {};
    const QString root = QStringLiteral("/Volumes/") + path.section(QLatin1Char('/'), 2, 2);
    if (QFileInfo(root).isSymLink())
        return {};   // "Macintosh HD" link to the system disk
    static const QByteArrayList network = {"smbfs", "afpfs", "nfs", "webdav", "ftp", "cifs"};
    if (network.contains(QStorageInfo(root).fileSystemType()))
        return {};
    return root;
#endif
}

std::shared_ptr<SizeIndex::Device> SizeIndex::device(const BackendPtr& b, const QString& root)
{
    const QString key = b->id() + QLatin1Char('|') + root;
    auto& d = m_devices[key];
    if (!d) {
        d = std::make_shared<Device>();
        d->key = key;
        d->backendId = b->id();
        d->root = root;
    }
    d->backend = b;
    return d;
}

std::shared_ptr<SizeIndex::Device> SizeIndex::find(const QString& backendId, const QString& path) const
{
    const QString p = normalize(path);
    std::shared_ptr<Device> best;
    for (const auto& d : m_devices) {
        if (d->backendId == backendId && within(p, d->root) && (!best || d->root.size() > best->root.size()))
            best = d;
    }
    return best;
}

bool SizeIndex::fresh(const Device& d)
{
    return d.scannedAt.isValid() && d.scannedAt.secsTo(QDateTime::currentDateTime()) < kTtlSecs;
}

void SizeIndex::restoreCached(const BackendPtr& b, const QString& root, int scanAfterMs)
{
    if (!b)
        return;
    const auto d = device(b, normalize(root));
    if (d->diskTried || d->scanning)
        return;
    d->diskTried = true;
    const QString key = d->key;
    auto* watcher = new QFutureWatcher<Snapshot>(this);
    connect(watcher, &QFutureWatcher<Snapshot>::finished, this, [this, watcher, d, scanAfterMs] {
        const Snapshot s = watcher->result();
        watcher->deleteLater();
        if (s.ok && !d->scanning) {
            d->sizes = s.sizes;
            d->scannedAt = s.at;
            d->eventId = s.eventId;
            emit changed(d->backendId);
            emit finished(d->backendId);
            if (canCatchUp(*d))
                catchUp(d);
        } else if (!s.ok && scanAfterMs >= 0) {
            QTimer::singleShot(scanAfterMs, this, [this, d] {
                if (!d->scanning && d->sizes.isEmpty())
                    startScan(d);
            });
        }
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [key] { return loadCache(key); }));
}

void SizeIndex::ensure(const BackendPtr& b, const QString& root, bool force)
{
    if (!b)
        return;
    const auto d = device(b, normalize(root.isEmpty() ? b->homePath() : root));
    if (d->scanning)
        return;
    const bool local = b->isLocal();

    if (!force && !d->diskTried) {
        // First show what an earlier session saved.
        d->diskTried = true;
        d->scanning = true;
        const QString key = d->key;
        auto* watcher = new QFutureWatcher<Snapshot>(this);
        connect(watcher, &QFutureWatcher<Snapshot>::finished, this, [this, watcher, d, local] {
            const Snapshot s = watcher->result();
            watcher->deleteLater();
            d->scanning = false;
            if (s.ok) {
                d->sizes = s.sizes;
                d->scannedAt = s.at;
                d->eventId = s.eventId;
                emit changed(d->backendId);
                emit finished(d->backendId);
            }
            if (local ? !d->sessionScanned : !fresh(*d)) {
                if (canCatchUp(*d))
                    catchUp(d);
                else
                    startScan(d);
            }
        });
        watcher->setFuture(QtConcurrent::run(m_pool, [key] { return loadCache(key); }));
        return;
    }
    if (!force && (local ? d->sessionScanned : fresh(*d)))
        return;
    startScan(d);
}

void SizeIndex::startScan(const std::shared_ptr<Device>& d)
{
    d->scanning = true;
    d->sessionScanned = true;
    d->error.clear();
    d->pending.clear();   // the full scan sees those changes anyway
    d->cancel = std::make_shared<std::atomic_bool>(false);
    *d->files = 0;
    const auto cancel = d->cancel;
    const auto files = d->files;
    const BackendPtr b = d->backend;
    const QString root = d->root;
    if (!m_progressTimer.isActive())
        m_progressTimer.start();
    emit changed(d->backendId);
#ifdef Q_OS_MACOS
    const quint64 eventId = b->isLocal() ? currentEventId() : 0;   // changes after this are replayed later
#else
    const quint64 eventId = 0;
#endif

    auto* watcher = new QFutureWatcher<ScanResult>(this);
    connect(watcher, &QFutureWatcher<ScanResult>::finished, this, [this, watcher, d, eventId] {
        const ScanResult r = watcher->result();
        watcher->deleteLater();
        d->scanning = false;
        if (r.ok) {
            discard(std::exchange(d->sizes, r.sizes));
            d->eventId = eventId;
            d->scannedAt = QDateTime::currentDateTime();
            save(d);
            // The whole disk is too busy to follow change by change; its parts (home, programs) are.
            if (d->backend->isLocal() && d->root != QLatin1String("/"))
                watch(d);
            shareWithInner(d, r.sizes);
        } else {
            d->error = r.error;
            if (!r.error.isEmpty() && r.error != Cancelled().message())
                Log::warning(QStringLiteral("Размеры папок"), d->root + QStringLiteral(": ") + r.error);
        }
        emit changed(d->backendId);
        emit finished(d->backendId);
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [b, root, cancel, files] {
        ScanResult r;
        try {
            r.sizes = b->scanTree(root, cancel.get(), [files](qint64 n) {
                qint64 cur = files->load();
                while (n > cur && !files->compare_exchange_weak(cur, n)) {
                }
            });
            r.ok = true;
        } catch (const FsError& e) {
            r.error = e.message();
        }
        return r;
    }));
}

// A big scan also brings fresh sizes for the smaller indexes inside it.
void SizeIndex::shareWithInner(const std::shared_ptr<Device>& d, const SizeMap& sizes)
{
    for (const auto& inner : std::as_const(m_devices)) {
        if (inner == d || inner->backendId != d->backendId || inner->scanning || !isUnder(inner->root, d->root))
            continue;
        const QString root = inner->root;
        const quint64 eventId = d->eventId;
        const QDateTime at = d->scannedAt;
        auto* watcher = new QFutureWatcher<SizeMap>(this);
        connect(watcher, &QFutureWatcher<SizeMap>::finished, this, [this, watcher, inner, eventId, at] {
            const SizeMap part = watcher->result();
            watcher->deleteLater();
            if (part.isEmpty() || inner->scanning || inner->refreshing || inner->eventId > eventId)
                return;
            discard(std::exchange(inner->sizes, part));
            inner->eventId = eventId;
            inner->scannedAt = at;
            inner->sessionScanned = true;
            save(inner);
            emit changed(inner->backendId);
        });
        watcher->setFuture(QtConcurrent::run(m_pool, [sizes, root] {
            SizeMap part;
            for (auto it = sizes.cbegin(); it != sizes.cend(); ++it) {
                if (within(it.key(), root))
                    part.insert(it.key(), it.value());
            }
            return part;
        }));
    }
}

bool SizeIndex::canCatchUp(const Device& d)
{
#ifdef Q_OS_MACOS
    return d.backend && d.backend->isLocal() && d.eventId != 0 && !d.sizes.isEmpty();
#else
    Q_UNUSED(d)
    return false;
#endif
}

void SizeIndex::catchUp(const std::shared_ptr<Device>& d)
{
#ifdef Q_OS_MACOS
    if (d->scanning)
        return;
    d->scanning = true;
    d->catchingUp = true;
    d->error.clear();
    d->pending.clear();
    d->cancel = std::make_shared<std::atomic_bool>(false);
    *d->files = 0;
    emit changed(d->backendId);
    const BackendPtr b = d->backend;
    const QString root = d->root;
    const quint64 since = d->eventId;
    const auto snapshot = std::make_shared<SizeMap>(d->sizes);   // shared, not copied
    const auto cancel = d->cancel;

    auto* watcher = new QFutureWatcher<Patch>(this);
    connect(watcher, &QFutureWatcher<Patch>::finished, this, [this, watcher, d] {
        const Patch r = watcher->result();
        watcher->deleteLater();
        d->scanning = false;
        d->catchingUp = false;
        if (!r.ok) {
            if (!d->cancel->load())
                startScan(d);   // the journal could not tell everything
            return;
        }
        applyPatch(d->sizes, r);
        d->eventId = r.eventId;
        d->scannedAt = QDateTime::currentDateTime();
        d->sessionScanned = true;
        save(d);
        if (d->root != QLatin1String("/"))
            watch(d);
        emit changed(d->backendId);
        emit finished(d->backendId);
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [b, root, since, snapshot, cancel] {
        const Patch patch = replayChanges(b, root, since, *snapshot, cancel);
        *snapshot = {};   // let go before the result is applied, or applying it would copy everything
        return patch;
    }));
#else
    startScan(d);
#endif
}

void SizeIndex::update(const BackendPtr& b, const QString& root)
{
    if (!b)
        return;
    const auto d = device(b, normalize(root.isEmpty() ? b->homePath() : root));
    if (d->scanning)
        return;
    if (canCatchUp(*d))
        catchUp(d);
    else if (!d->diskTried)
        ensure(b, root, false);   // saved sizes first, then catch-up or a scan
    else
        startScan(d);
}

bool SizeIndex::catchingUp(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d && d->catchingUp;
}

void SizeIndex::refresh(const BackendPtr& b, const QString& dir, const QStringList& changedNames)
{
    if (!b)
        return;
    const QString path = normalize(dir);
    const auto d = find(b->id(), path);
    if (!d || d->scanning || d->sizes.isEmpty() || b->skipInScan(path))
        return;
    for (const Job& j : std::as_const(d->pending)) {
        if (j.dir == path && j.changed == changedNames)
            return;   // already queued
    }
    d->pending.append({b, path, changedNames});
    runNextRefresh(d);
}

void SizeIndex::runNextRefresh(const std::shared_ptr<Device>& d)
{
    // One refresh at a time per index keeps parent totals consistent; it takes everything that waits.
    if (d->refreshing || d->scanning || d->saving || d->pending.isEmpty())
        return;
    d->refreshing = true;
    Changes changes;
    for (const Job& job : std::as_const(d->pending)) {
        if (job.deep)
            changes.deep.insert(job.dir);
        QSet<QString>& names = changes.dirs[job.dir];
        for (const QString& n : job.changed)
            names.insert(n);
    }
    d->running = std::exchange(d->pending, {});
    const auto snapshot = std::make_shared<SizeMap>(d->sizes);   // shared, not copied
    const auto cancel = d->cancel;
    const BackendPtr b = d->backend;
    const QString root = d->root;

    auto* watcher = new QFutureWatcher<Patch>(this);
    connect(watcher, &QFutureWatcher<Patch>::finished, this, [this, watcher, d] {
        const Patch patch = watcher->result();
        watcher->deleteLater();
        d->refreshing = false;
        if (std::exchange(d->outdated, false) && !d->scanning)
            d->pending = d->running + d->pending;
        else if (patch.ok && !d->scanning && !(patch.set.isEmpty() && patch.remove.isEmpty())) {
            applyPatch(d->sizes, patch);
            saveSoon(d);
            emit changed(d->backendId);
        }
        runNextRefresh(d);
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [b, root, snapshot, changes, cancel] {
        const Patch patch = computePatch(b, root, *snapshot, changes, cancel.get());
        *snapshot = {};   // let go before the result is applied, or applying it would copy everything
        return patch;
    }));
}

void SizeIndex::rename(const QString& backendId, const QString& from, const QString& to)
{
    const QString a = normalize(from), b = normalize(to);
    for (const auto& d : std::as_const(m_devices)) {
        if (d->backendId != backendId || !d->sizes.contains(a))
            continue;   // a file, or a folder nobody counted
        SizeMap moved;
        for (auto it = d->sizes.begin(); it != d->sizes.end();) {
            if (within(it.key(), a)) {
                moved.insert(b + it.key().mid(a.size()), it.value());
                it = d->sizes.erase(it);
            } else {
                ++it;
            }
        }
        d->sizes.insert(moved);
        for (QList<Job>* jobs : {&d->pending, &d->running}) {
            for (Job& j : *jobs) {
                if (within(j.dir, a))
                    j.dir = b + j.dir.mid(a.size());
            }
        }
        d->outdated = d->refreshing;
    }
}

void SizeIndex::save(const std::shared_ptr<Device>& d)
{
    if (d->saving) {
        saveSoon(d);
        return;
    }
    d->saving = true;
    const QString key = d->key;
    const QDateTime at = d->scannedAt;
    const quint64 eventId = d->eventId;
    const auto sizes = std::make_shared<SizeMap>(d->sizes);
    auto* watcher = new QFutureWatcher<QByteArray>(this);
    connect(watcher, &QFutureWatcher<QByteArray>::finished, this, [this, watcher, d, key] {
        const QByteArray packed = watcher->result();
        watcher->deleteLater();
        d->saving = false;
        // The slow half (packing, the Keychain, the disk) no longer holds the sizes up.
        m_writer->start([key, packed] { writeCache(key, packed); });
        runNextRefresh(d);
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [key, at, eventId, sizes] {
        const QByteArray packed = packCache(key, at, eventId, *sizes);
        *sizes = {};
        return packed;
    }));
}

void SizeIndex::saveSoon(const std::shared_ptr<Device>& d)
{
    // The Mac changes all the time and its index is big: written every ten minutes and on quitting.
    // Whatever a crash loses is read again from the system's own record of changes.
    if (d->saveQueued)
        return;
    d->saveQueued = true;
    QTimer::singleShot(d->backend->isLocal() ? 600000 : 3000, this, [this, d] {
        d->saveQueued = false;
        save(d);
    });
}

void SizeIndex::watch(const std::shared_ptr<Device>& d)
{
#ifndef Q_OS_MACOS
    Q_UNUSED(d)   // live updates use FSEvents; elsewhere sizes are rescanned once per session
#else
    if (d->stream)
        return;
    CFStringRef root = d->root.toCFString();
    CFArrayRef paths = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&root), 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context{};
    d->stream = FSEventStreamCreate(nullptr, fsCallback, &context, paths,
                                    d->eventId ? d->eventId : kFSEventStreamEventIdSinceNow, 2.0,
                                    kFSEventStreamCreateFlagNone);
    CFRelease(paths);
    CFRelease(root);
    if (!d->stream)
        return;
    static dispatch_queue_t queue = dispatch_queue_create("folix.fsevents", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(static_cast<FSEventStreamRef>(d->stream), queue);
    FSEventStreamStart(static_cast<FSEventStreamRef>(d->stream));
#endif
}

void SizeIndex::onFsEvents(const QStringList& dirs, const QStringList& deep)
{
    for (const QString& dir : deep)
        m_fsDeep.insert(dir);
    for (const QString& dir : dirs)
        m_fsPending.insert(dir);
    if (!m_fsTimer.isActive())
        m_fsTimer.start();
}

void SizeIndex::flushFsEvents()
{
    const QSet<QString> dirs = std::exchange(m_fsPending, {});
    // Collected first, then read together.
    QSet<std::shared_ptr<Device>> touched;
    for (const QString& dir : dirs) {
        const auto d = find(QStringLiteral("local"), dir);
        if (d && d->stream && !d->scanning && d->sizes.contains(dir)) {
            d->pending.append({d->backend, dir, {}});
            touched.insert(d);
        }
    }
    for (const QString& dir : std::exchange(m_fsDeep, {})) {
        for (const auto& d : std::as_const(m_devices)) {
            if (!d->stream || d->scanning)
                continue;
            const QString top = within(d->root, dir) ? d->root : dir;
            if (within(top, d->root) && d->sizes.contains(top)) {
                d->pending.append({d->backend, top, {}, true});
                touched.insert(d);
            }
        }
    }
    for (const auto& d : std::as_const(touched))
        runNextRefresh(d);
}

qint64 SizeIndex::size(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d ? d->sizes.value(normalize(path), -1) : -1;
}

bool SizeIndex::has(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d && !d->sizes.isEmpty();
}

bool SizeIndex::scanning(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d && d->scanning;
}

qint64 SizeIndex::scannedFiles(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d ? d->files->load() : 0;
}

QDateTime SizeIndex::scannedAt(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d ? d->scannedAt : QDateTime();
}

QString SizeIndex::lastError(const QString& backendId, const QString& path) const
{
    const auto d = find(backendId, path);
    return d ? d->error : QString();
}

void SizeIndex::shutdown()
{
    for (const auto& d : std::as_const(m_devices)) {
        *d->cancel = true;
#ifdef Q_OS_MACOS
        if (d->stream) {
            auto stream = static_cast<FSEventStreamRef>(d->stream);
            FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
            FSEventStreamRelease(stream);
            d->stream = nullptr;
        }
#endif
        if (!d->sizes.isEmpty() && (d->saveQueued || d->saving))   // keep the latest sizes
            m_writer->start([key = d->key, packed = packCache(d->key, d->scannedAt, d->eventId, d->sizes)] {
                writeCache(key, packed);
            });
    }
    m_writer->waitForDone();
}
