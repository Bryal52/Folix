// Checks the Trash: Recycle Bin $I parsing, free names, Folix's own records, listing and putting back.
// Run: cmake --build build --target tst_trash && build/tst_trash [/Volumes/Test]
// With a volume argument it also checks what Finder deleted there (its .Trashes/<uid>/.DS_Store).
#include "LocalBackend.h"
#include "Trash.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QtEndian>
#include <cstdio>

#ifdef Q_OS_MACOS
#include <unistd.h>
#endif

static int fails = 0;
#define CHECK(c, msg) do { if (c) std::printf("ok   %s\n", msg); else { std::printf("FAIL %s\n", msg); ++fails; } } while (0)

static void write(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return;
    f.write(data);
}

static QByteArray infoFile(int version, qint64 size, qint64 filetime, const QString& path)
{
    QByteArray d(24, '\0');
    qToLittleEndian<qint64>(version, d.data());
    qToLittleEndian<qint64>(size, d.data() + 8);
    qToLittleEndian<qint64>(filetime, d.data() + 16);
    QString p = path;
    if (version == 2) {
        QByteArray n(4, '\0');
        qToLittleEndian<quint32>(quint32(p.size() + 1), n.data());
        d += n;
    } else {
        p = p.leftJustified(260, QChar(0));
    }
    for (QChar c : std::as_const(p)) {
        char b[2];
        qToLittleEndian<quint16>(c.unicode(), b);
        d.append(b, 2);
    }
    if (version == 2)
        d.append(2, '\0');
    return d;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("tst_trash"));
    QFile::remove(Trash::storeFile());

    // ---- Recycle Bin $I files ----
    {
        const qint64 ft = 116444736000000000LL + qint64(1700000000) * 10000000LL;   // 2023-11-14 22:13:20 UTC
        QString path;
        qint64 size = 0;
        QDateTime at;
        CHECK(Trash::parseRecycleInfo(infoFile(2, 12345, ft, QStringLiteral("C:\\Users\\me\\Desktop\\отчёт.docx")), &path, &size, &at),
              "$I version 2 parsed");
        CHECK(path == QStringLiteral("C:/Users/me/Desktop/отчёт.docx"), "$I v2: original path");
        CHECK(size == 12345, "$I v2: size");
        CHECK(at.toSecsSinceEpoch() == 1700000000, "$I v2: deletion time");
        CHECK(Trash::parseRecycleInfo(infoFile(1, 7, ft, QStringLiteral("D:\\a\\b.txt")), &path, &size, &at)
                  && path == QStringLiteral("D:/a/b.txt") && size == 7,
              "$I version 1 parsed");
        CHECK(!Trash::parseRecycleInfo(QByteArray(10, '\1'), &path, &size, &at), "garbage is not a $I file");
        CHECK(!Trash::parseRecycleInfo(infoFile(3, 1, ft, QStringLiteral("C:\\x")), &path, &size, &at), "unknown $I version refused");
    }

    QDir tmp(QStringLiteral("/private/tmp/folix-trash-test/tst"));
    tmp.removeRecursively();
    QDir().mkpath(tmp.path());

    // ---- free names ----
    write(tmp.filePath(QStringLiteral("a.txt")), "1");
    write(tmp.filePath(QStringLiteral("a (2).txt")), "2");
    CHECK(Trash::freeName(tmp.filePath(QStringLiteral("a.txt"))) == tmp.filePath(QStringLiteral("a (3).txt")), "free name skips taken ones");
    QDir().mkpath(tmp.filePath(QStringLiteral("dir.v1")));
    CHECK(Trash::freeName(tmp.filePath(QStringLiteral("dir.v1")), true) == tmp.filePath(QStringLiteral("dir.v1 (2)")),
          "free name of a folder keeps the dot");
    CHECK(Trash::freeName(tmp.filePath(QStringLiteral(".env"))) == tmp.filePath(QStringLiteral(".env (2)")),
          "free name of a dot file");

    // ---- .DS_Store garbage does not crash ----
    {
        QByteArray junk("\0\0\0\1Bud1", 8);
        junk += QByteArray(64, '\xff');
        CHECK(Trash::readDsStore(junk).isEmpty(), "broken .DS_Store gives nothing");
        CHECK(Trash::readDsStore(QByteArray()).isEmpty(), "empty .DS_Store gives nothing");
    }

    // ---- moved by Folix (LocalBackend::moveToTrash), listed, put back ----
    LocalBackend local;
    const QString f1 = tmp.filePath(QStringLiteral("folix-trash-one.txt"));
    const QString d1 = tmp.filePath(QStringLiteral("folix-trash-dir"));
    write(f1, QByteArray(1000, 'x'));
    write(d1 + QStringLiteral("/in/x.bin"), QByteArray(3000, 'y'));
    write(d1 + QStringLiteral("/y.bin"), QByteArray(500, 'z'));
    local.moveToTrash(f1);
    local.moveToTrash(d1);
    CHECK(!QFileInfo::exists(f1) && !QFileInfo::exists(d1), "moved to the Trash");

    Trash::Listing l = Trash::list();
    if (!l.denied.isEmpty())
        std::printf("note: cannot list %s (no Full Disk Access) — only Folix's records are used there\n",
                    qPrintable(l.denied.join(QStringLiteral(", "))));
    const Trash::Item* i1 = nullptr;
    const Trash::Item* i2 = nullptr;
    for (const Trash::Item& i : std::as_const(l.items)) {
        if (i.originalPath() == f1)
            i1 = &i;
        if (i.originalPath() == d1)
            i2 = &i;
    }
    CHECK(i1 && i1->deletedExact && i1->size == 1000 && i1->name == QStringLiteral("folix-trash-one.txt"),
          "file trashed by Folix: original place, size, time");
    CHECK(i2 && i2->isDir && i2->size == 3500, "folder trashed by Folix: total size");
    CHECK(l.items.size() < 2 || l.items.first().deleted >= l.items.last().deleted, "newest first");

    if (i1 && i2) {
        const Trash::Item item1 = *i1, item2 = *i2;
        QString err;
        CHECK(Trash::restore(item1, item1.originalPath(), &err) && QFile(f1).size() == 1000, "file put back");
        // Something with the folder's name appeared meanwhile: keep both.
        QDir().mkpath(d1);
        CHECK(!Trash::restore(item2, item2.originalPath(), &err), "does not overwrite an existing folder");
        const QString free = Trash::freeName(item2.originalPath(), true);
        CHECK(Trash::restore(item2, free, &err) && QFile(free + QStringLiteral("/in/x.bin")).size() == 3000,
              "folder put back under a free name");
        l = Trash::list();
        bool still = false;
        for (const Trash::Item& i : std::as_const(l.items))
            still |= i.path == item1.path || i.path == item2.path;
        CHECK(!still, "put-back items gone from the list");
    }

    // ---- removing for good ----
    const QString f2 = tmp.filePath(QStringLiteral("folix-trash-two.txt"));
    write(f2, "bye");
    local.moveToTrash(f2);
    l = Trash::list();
    for (const Trash::Item& i : std::as_const(l.items)) {
        if (i.originalPath() == f2) {
            QString err;
            const QString where = i.path;
            CHECK(Trash::removeForever(i, &err) && !QFileInfo::exists(where), "removed for good");
        }
    }

    // ---- what Finder deleted on a volume ----
    if (argc > 1) {
        const QString volume = QString::fromLocal8Bit(argv[1]);
        const QString bin = volume + QStringLiteral("/.Trashes/") + QString::number(getuid());
        const auto pb = Trash::readDsStoreFile(bin + QStringLiteral("/.DS_Store"));
        for (auto it = pb.begin(); it != pb.end(); ++it)
            std::printf("     .DS_Store: %s <- %s | %s\n", qPrintable(it.key()), qPrintable(it->folder), qPrintable(it->name));
        CHECK(!pb.isEmpty(), "Finder's put-back records read");
        l = Trash::list();
        int fromVolume = 0;
        for (const Trash::Item& i : std::as_const(l.items)) {
            if (!i.path.startsWith(bin))
                continue;
            ++fromVolume;
            std::printf("     %s -> %s (%lld bytes, %s)\n", qPrintable(QFileInfo(i.path).fileName()), qPrintable(i.originalPath()),
                        i.size, qPrintable(i.deleted.toString(Qt::ISODate)));
        }
        CHECK(fromVolume > 0, "items in the volume's Trash listed");
        const Trash::Item* a = nullptr;
        for (const Trash::Item& i : std::as_const(l.items))
            if (i.path.startsWith(bin) && i.originalPath() == volume + QStringLiteral("/docs/a.txt"))
                a = &i;
        CHECK(a != nullptr, "Finder-deleted a.txt has its original place");
        if (a) {
            QString err;
            const Trash::Item item = *a;
            CHECK(Trash::restore(item, item.originalPath(), &err) && QFileInfo::exists(volume + QStringLiteral("/docs/a.txt")),
                  "Finder-deleted file put back");
        }
    }

#ifdef Q_OS_MACOS
    {   // Deleting for good in two steps, in a make-believe Trash
        const QString t = tmp.path() + QStringLiteral("/.Trash");
        const QString note = Trash::storeFile() + QStringLiteral(".erase");
        auto item = [&](const QString& name, bool dir) {
            Trash::Item i;
            i.path = t + QLatin1Char('/') + name;
            i.name = name;
            i.isDir = dir;
            return i;
        };
        auto waiting = [&] { return QDir(t).entryList({QStringLiteral(".folix-deleting-*")}, QDir::AllEntries | QDir::Hidden).size(); };
        for (int k = 0; k < 500; ++k)
            write(t + QStringLiteral("/big/d%1/f%2").arg(k % 20).arg(k), "x");
        write(t + QStringLiteral("/one.txt"), "x");
        write(t + QStringLiteral("/stays.txt"), "x");
        write(tmp.path() + QStringLiteral("/outside/precious"), "x");
        QFile::link(tmp.path() + QStringLiteral("/outside"), t + QStringLiteral("/big/link"));
        CHECK(Trash::setAside({item(QStringLiteral("big"), true), item(QStringLiteral("one.txt"), false)}).isEmpty()
                  && waiting() == 2 && !QFileInfo::exists(t + QStringLiteral("/big")), "gone from the Trash at once");
        // As after a crash: nothing but the note tells what is left to do.
        CHECK(Trash::eraseSetAside().isEmpty() && waiting() == 0 && !QFileInfo::exists(note), "really deleted afterwards");
        CHECK(QFileInfo::exists(t + QStringLiteral("/stays.txt"))
                  && QFileInfo::exists(tmp.path() + QStringLiteral("/outside/precious")), "nothing else is touched");

        write(t + QStringLiteral("/locked/in/file"), "x");
        QFile::setPermissions(t + QStringLiteral("/locked/in"), QFile::ReadOwner | QFile::ExeOwner);
        Trash::setAside({item(QStringLiteral("locked"), true)});
        const QStringList errors = Trash::eraseSetAside();
        CHECK(errors.size() == 1 && errors.first().contains(QStringLiteral("locked"))
                  && QFileInfo::exists(t + QStringLiteral("/locked/in/file")) && waiting() == 0,
              "what cannot be deleted comes back and is reported");
        QFile::setPermissions(t + QStringLiteral("/locked/in"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        // A damaged note must never delete anything else.
        const QString victim = tmp.path() + QStringLiteral("/outside");
        write(note, "{\"path\":\"" + victim.toUtf8() + "\",\"original\":\"" + t.toUtf8() + "/x\"}\n{\"path\":\"" + t.toUtf8()
                        + "/stays.txt\",\"original\":\"" + t.toUtf8() + "/y\"}\n");
        Trash::eraseSetAside();
        CHECK(QFileInfo::exists(victim + QStringLiteral("/precious")) && QFileInfo::exists(t + QStringLiteral("/stays.txt")),
              "a damaged note deletes nothing");
        QFile::remove(note);
    }
#endif

    tmp.removeRecursively();
    QFile::remove(Trash::storeFile());
    QDir().rmdir(QFileInfo(Trash::storeFile()).absolutePath());
    std::printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
    return fails ? 1 : 0;
}
