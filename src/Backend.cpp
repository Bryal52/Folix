#include "Backend.h"

#include <QHash>
#include <QRegularExpression>

#ifdef Q_OS_WIN
// On Windows "/" is the list of drives; "C:" in it opens "C:/".
static bool isDriveName(const QString& s)
{
    return s.size() == 2 && s[0].isLetter() && s[1] == QLatin1Char(':');
}
#endif

bool safeName(const QString& name)
{
    if (name.isEmpty() || name.contains(QLatin1Char('/')) || name.contains(QChar(0)))
        return false;
#ifdef Q_OS_WIN
    if (name.contains(QLatin1Char('\\')) || name.contains(QLatin1Char(':')))
        return false;
#endif
    return true;
}

QString joinPath(const QString& dir, const QString& name)
{
#ifdef Q_OS_WIN
    if (dir == QLatin1String("/") && isDriveName(name))
        return name + QLatin1Char('/');
#endif
    if (dir.isEmpty())
        return name;
    if (dir.endsWith(QLatin1Char('/')))
        return dir + name;
    return dir + QLatin1Char('/') + name;
}

QString parentPath(const QString& path)
{
    QString p = path;
    while (p.size() > 1 && p.endsWith(QLatin1Char('/')))
        p.chop(1);
    const int i = p.lastIndexOf(QLatin1Char('/'));
    if (i <= 0)
        return QStringLiteral("/");
#ifdef Q_OS_WIN
    if (isDriveName(p.left(i)))
        return p.left(i) + QLatin1Char('/');   // "C:/Users" -> "C:/"
#endif
    return p.left(i);
}

QString baseName(const QString& path)
{
    QString p = path;
    while (p.size() > 1 && p.endsWith(QLatin1Char('/')))
        p.chop(1);
    return p.mid(p.lastIndexOf(QLatin1Char('/')) + 1);
}

void groupSplitParts(QList<Entry>& entries)
{
    if (std::none_of(entries.cbegin(), entries.cend(), [](const Entry& e) {
            return e.name.size() > 6 && QStringView(e.name).sliced(e.name.size() - 6).startsWith(QLatin1String(".666"));
        }))
        return;   // almost every folder
    static const QRegularExpression re(QStringLiteral("^(.+)\\.666\\d\\d$"));
    QHash<QString, int> groups;
    QList<Entry> out;
    out.reserve(entries.size());
    for (const Entry& e : entries) {
        const auto m = re.match(e.name);
        if (e.isDir || !m.hasMatch()) {
            out.append(e);
            continue;
        }
        const QString base = m.captured(1);
        auto it = groups.find(base);
        if (it == groups.end()) {
            Entry g;
            g.name = base;
            g.size = 0;
            g.mtime = e.mtime;
            g.hidden = e.hidden;
            it = groups.insert(base, out.size());
            out.append(g);
        }
        Entry& g = out[*it];
        g.parts.append(e.name);
        g.partSizes.append(qMax<qint64>(0, e.size));
        g.size += qMax<qint64>(0, e.size);
    }
    for (Entry& e : out) {
        if (e.parts.size() < 2)
            continue;
        // keep sizes aligned with sorted part names
        QList<QPair<QString, qint64>> zipped;
        for (int i = 0; i < e.parts.size(); ++i)
            zipped.append({e.parts[i], e.partSizes[i]});
        std::sort(zipped.begin(), zipped.end());
        for (int i = 0; i < zipped.size(); ++i) {
            e.parts[i] = zipped[i].first;
            e.partSizes[i] = zipped[i].second;
        }
    }
    entries = out;
}

QStringList realNames(const Entry& e)
{
    return e.parts.isEmpty() ? QStringList{e.name} : e.parts;
}

void Backend::removeRecursive(const QString& path)
{
    for (const Entry& e : list(path)) {
        const QString child = joinPath(path, e.name);
        if (e.isDir)
            removeRecursive(child);
        else
            removeFile(child);
    }
    removeDir(path);
}

SizeMap aggregateSizes(const QString& root, const SizeMap& own)
{
    // Longest paths first (a path is always longer than its parent's), so every folder already holds
    // its children's totals when it is added up.
    SizeMap total = own;
    std::vector<std::vector<SizeMap::iterator>> byLength;
    total.detach();   // no insertions below: the iterators stay valid
    for (auto it = total.begin(); it != total.end(); ++it) {
        const size_t length = size_t(it.key().size());
        if (length >= byLength.size())
            byLength.resize(length + 1);
        byLength[length].push_back(it);
    }
    for (size_t length = byLength.size(); length-- > 0;) {
        for (const SizeMap::iterator& d : byLength[length]) {
            if (d.key() == root)
                continue;
            const QString parent = parentPath(d.key());
            if (parent.size() >= d.key().size())
                continue;   // the top itself
            const auto it = total.find(parent);
            if (it != total.end())
                *it += *d;
        }
    }
    return total;
}

SizeMap Backend::scanTree(const QString& root, const std::atomic_bool* cancel, const ScanProgress& progress)
{
    SizeMap own;
    own.insert(root, 0);
    QStringList queue{root};
    qint64 files = 0;
    while (!queue.isEmpty()) {
        if (cancel && *cancel)
            throw Cancelled();
        const QString dir = queue.takeLast();
        QList<Entry> entries;
        try {
            entries = list(dir);
        } catch (const Cancelled&) {
            throw;
        } catch (const FsError&) {
            if (dir == root)
                throw;
            continue;
        }
        for (const Entry& e : std::as_const(entries)) {
            if (e.isLink)
                continue;
            const QString path = joinPath(dir, e.name);
            if (e.isDir) {
                if (skipInScan(path))
                    continue;
                own.insert(path, 0);
                queue.append(path);
            } else {
                own[dir] += qMax<qint64>(0, e.size);
                ++files;
            }
        }
        if (progress)
            progress(files);
    }
    return aggregateSizes(root, own);
}

void Backend::readFolder(const QString& dir, qint64* ownBytes, QStringList* subfolders)
{
    qint64 sum = 0;
    for (const Entry& e : list(dir)) {
        if (e.isLink)
            continue;
        if (e.isDir)
            subfolders->append(e.name);
        else
            sum += qMax<qint64>(0, e.size);
    }
    *ownBytes = sum;
}

qint64 Backend::dirSize(const QString& path, const std::atomic_bool* cancel)
{
    qint64 total = 0;
    for (const Entry& e : list(path)) {
        if (cancel && *cancel)
            throw Cancelled();
        if (e.isDir)
            total += dirSize(joinPath(path, e.name), cancel);
        else if (e.size > 0)
            total += e.size;
    }
    return total;
}
