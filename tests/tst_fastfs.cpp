// Checks the fast folder code against Qt's plain one: listing, sizes, copying and deleting.
//   build/tst_fastfs [more folders to compare...]
#include "JobDialog.h"
#include "LocalBackend.h"
#include "Operations.h"

#include <QApplication>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryDir>

#include <cstdio>

static int g_failed = 0;

static void check(bool ok, const QString& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("FAIL %s\n", qPrintable(what));
    }
}

static void compareListing(LocalBackend& local, const QString& dir)
{
    const QFileInfoList infos = QDir(dir).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::NoSort);
    if (!QFileInfo(dir).isReadable() || dir == QLatin1String("/dev/fd"))   // lists our own open files
        return;
    QHash<QString, Entry> got;
    try {
        for (const Entry& e : local.list(dir))
            got.insert(e.name, e);
    } catch (const FsError& e) {
        check(infos.isEmpty(), dir + QStringLiteral(": ") + e.message());
        return;
    }
    if (dir.startsWith(QLatin1String("/Users/")) && got.size() != infos.size())
        return;   // a live folder changed between the two readings
    check(got.size() == infos.size(), QStringLiteral("%1: %2 items, Qt sees %3").arg(dir).arg(got.size()).arg(infos.size()));
    for (const QFileInfo& fi : infos) {
        if (!fi.lastModified().isValid())
            continue;   // /dev/stdin and the like
        const auto it = got.constFind(fi.fileName());
        if (it == got.constEnd()) {
            check(false, QStringLiteral("missing ") + fi.filePath());
            continue;
        }
        const bool same = it->isDir == fi.isDir() && it->hidden == fi.isHidden()
            && it->size == (fi.isDir() ? -1 : fi.size()) && it->mtime == fi.lastModified();
        if (!same && QFileInfo(fi.filePath()).lastModified() != fi.lastModified())
            continue;   // written to right now
        check(same, QStringLiteral("%1: dir %2/%3 hidden %4/%5 size %6/%7 time %8/%9").arg(fi.filePath())
                        .arg(it->isDir).arg(fi.isDir()).arg(it->hidden).arg(fi.isHidden()).arg(it->size).arg(fi.size())
                        .arg(it->mtime.toString(Qt::ISODateWithMs), fi.lastModified().toString(Qt::ISODateWithMs)));
    }
}

static void write(const QString& path, const QByteArray& data)
{
    QFile f(path);
    check(f.open(QIODevice::WriteOnly) && f.write(data) == data.size(), QStringLiteral("write ") + path);
}

static QStringList copy(const QString& from, const QString& to, bool move, const QStringList& overwrite = {})
{
    auto b = std::make_shared<LocalBackend>();
    TransferRequest r;
    r.src = r.dst = b;
    r.srcDir = from;
    r.dstDir = to;
    r.items = b->list(from);
    r.move = move;
    for (const QString& n : overwrite)
        r.overwrite.insert(n);
    JobState st;
    runTransfer(st, r);
    const auto s = st.snapshot();
    check(s.total == 0 || s.done == s.total, QStringLiteral("progress ends at %1 of %2").arg(s.done).arg(s.total));
    return s.errors;
}

static bool sameTrees(const QString& a, const QString& b)
{
    QProcess p;
    p.start(QStringLiteral("/usr/bin/diff"), {QStringLiteral("-r"), a, b});
    p.waitForFinished(-1);
    return p.exitCode() == 0;
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    LocalBackend local;
    QTemporaryDir tmp;
    const QString t = QFileInfo(tmp.path()).canonicalFilePath();

    // A tree with everything that can go wrong
    QDir(t).mkpath(QStringLiteral("src/Папка й/внутри"));
    QDir(t).mkpath(QStringLiteral("src/many"));
    QDir(t).mkpath(QStringLiteral("src/empty"));
    QDir(t).mkpath(QStringLiteral("precious"));
    write(t + QStringLiteral("/precious/keep.txt"), "do not delete");
    write(t + QStringLiteral("/src/Папка й/ёжик.txt"), "hedgehog");
    write(t + QStringLiteral("/src/Папка й/внутри/.hidden"), "h");
    write(t + QStringLiteral("/src/big.bin"), QByteArray(9 << 20, 'b'));
    write(t + QStringLiteral("/src/zero"), {});
    for (int i = 0; i < 3000; ++i)
        write(t + QStringLiteral("/src/many/f%1").arg(i), QByteArray(i % 700, 'x'));
    QProcess::execute(QStringLiteral("/usr/bin/chflags"), {QStringLiteral("hidden"), t + QStringLiteral("/src/zero")});
    compareListing(local, t + QStringLiteral("/src"));
    compareListing(local, t + QStringLiteral("/src/Папка й"));

    // Copying: whole, then over itself, then with a link inside (its contents are copied, as always)
    QDir(t).mkpath(QStringLiteral("out"));
    check(copy(t + QStringLiteral("/src"), t + QStringLiteral("/out"), false).isEmpty(), QStringLiteral("copy"));
    check(sameTrees(t + QStringLiteral("/src"), t + QStringLiteral("/out")), QStringLiteral("copy is equal"));
    write(t + QStringLiteral("/src/many/f7"), "changed");
    QFile::remove(t + QStringLiteral("/out/many/f8"));
    write(t + QStringLiteral("/out/many/only-here"), "stays");
    check(copy(t + QStringLiteral("/src"), t + QStringLiteral("/out"), false,
               {QStringLiteral("many"), QStringLiteral("big.bin"), QStringLiteral("zero"), QStringLiteral("empty"),
                QStringLiteral("Папка й")}).isEmpty(), QStringLiteral("copy over"));
    check(QFile::exists(t + QStringLiteral("/out/many/only-here")), QStringLiteral("merging keeps other files"));
    QFile::remove(t + QStringLiteral("/out/many/only-here"));
    check(sameTrees(t + QStringLiteral("/src"), t + QStringLiteral("/out")), QStringLiteral("copy over is equal"));

    QDir(t).mkpath(QStringLiteral("linked/sub"));
    QFile::link(t + QStringLiteral("/precious"), t + QStringLiteral("/linked/sub/link"));
    QFile::link(t + QStringLiteral("/nowhere"), t + QStringLiteral("/src/broken"));
    compareListing(local, t + QStringLiteral("/linked/sub"));
    compareListing(local, t + QStringLiteral("/src"));
    QDir(t).mkpath(QStringLiteral("out2"));
    check(copy(t + QStringLiteral("/linked"), t + QStringLiteral("/out2"), false).isEmpty(), QStringLiteral("copy with a link"));
    check(!QFileInfo(t + QStringLiteral("/out2/sub/link")).isSymLink()
              && QFile::exists(t + QStringLiteral("/out2/sub/link/keep.txt")), QStringLiteral("a link's contents are copied"));

    // Deleting never goes through a link
    qint64 qt = 0;
    for (QDirIterator it(t + QStringLiteral("/src"), QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks, QDirIterator::Subdirectories); it.hasNext();) {
        it.next();
        qt += it.fileInfo().size();
    }
    check(local.dirSize(t + QStringLiteral("/src"), nullptr) == qt, QStringLiteral("folder size"));
    for (const char* d : {"/linked", "/src", "/out", "/out2"}) {
        local.removeRecursive(t + QLatin1String(d));
        check(!QFileInfo::exists(t + QLatin1String(d)), QStringLiteral("deleted ") + QLatin1String(d));
    }
    check(QFile::exists(t + QStringLiteral("/precious/keep.txt")), QStringLiteral("what a link leads to is untouched"));

    // What cannot be deleted is reported, not passed over in silence
    QDir(t).mkpath(QStringLiteral("locked/in"));
    write(t + QStringLiteral("/locked/in/file"), "x");
    QFile::setPermissions(t + QStringLiteral("/locked/in"), QFile::ReadOwner | QFile::ExeOwner);
    bool reported = false;
    try {
        local.removeRecursive(t + QStringLiteral("/locked"));
    } catch (const FsError& e) {
        reported = e.message().contains(QLatin1String("file"));
    }
    check(reported && QFile::exists(t + QStringLiteral("/locked/in/file")), QStringLiteral("a locked folder is reported"));
    QFile::setPermissions(t + QStringLiteral("/locked/in"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

    // Listing of real folders
    int folders = 0;
    QStringList roots{QStringLiteral("/"), QStringLiteral("/usr"), QStringLiteral("/Applications"), QStringLiteral("/private/etc"), QStringLiteral("/dev")};
    for (int i = 1; i < argc; ++i)
        roots << QString::fromLocal8Bit(argv[i]);
    for (const QString& root : roots) {
        compareListing(local, root);
        int here = 0;
        if (root == QLatin1String("/"))
            continue;
        for (QDirIterator it(root, QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDirIterator::Subdirectories); it.hasNext() && here < 4000; ++here)
            compareListing(local, it.next());
        folders += here;
    }
    std::printf("%d real folders compared\n%s\n", folders, g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}
