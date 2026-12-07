// Checks «Глубокая очистка» on a throw-away tree under /private/tmp: the overwrite really changes
// the bytes, symlink targets and other hard links survive, read-only and locked files go too,
// cancel stops cleanly. Run: cmake --build build --target tst_shred && build/tst_shred
#include "Backend.h"
#include "JobDialog.h"
#include "Shred.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <cstdio>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

static int fails = 0;
#define CHECK(c, msg) do { if (c) std::printf("ok   %s\n", msg); else { std::printf("FAIL %s\n", msg); ++fails; } } while (0)

static QByteArray pattern(qint64 bytes)
{
    QByteArray data(int(bytes), Qt::Uninitialized);
    for (int i = 0; i < data.size(); ++i)
        data[i] = char('A' + i % 26);
    return data;
}

static void write(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    (void)f.open(QIODevice::WriteOnly);
    f.write(data);
}

static QByteArray read(const QString& path)
{
    QFile f(path);
    (void)f.open(QIODevice::ReadOnly);
    return f.readAll();
}

static bool gone(const QString& path)
{
    struct stat sb;
    return ::lstat(QFile::encodeName(path).constData(), &sb) != 0;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp(QStringLiteral("/private/tmp/folix-shred-test-XXXXXX"));
    if (!tmp.isValid() || !tmp.path().startsWith(QLatin1String("/private/tmp/folix-shred-test-"))) {
        std::printf("FAIL no temp folder\n");
        return 1;
    }
    const QString root = tmp.path();
    std::printf("temp: %s\n", qPrintable(root));

    // 1. The overwrite step alone: same size, new bytes.
    {
        const QString f = root + QStringLiteral("/plain.txt");
        const QByteArray before = pattern(10000);
        write(f, before);
        const Shred::Wipe w = Shred::overwrite(f, 1);
        const QByteArray after = read(f);
        CHECK(w == Shred::Wipe::Done, "overwrite: done");
        CHECK(after.size() >= before.size(), "overwrite: whole file covered");
        int same = 0;
        for (int i = 0; i < before.size(); ++i)
            same += before[i] == after[i];
        std::printf("     bytes still equal by chance: %d of %d\n", same, int(before.size()));
        CHECK(same < before.size() / 50, "overwrite: content replaced with random data");
        CHECK(!after.contains("ABCDEFGHIJKLMNOP"), "overwrite: no trace of the old text");
        const QByteArray once = after;
        Shred::overwrite(f, 3);
        CHECK(read(f) != once, "overwrite: 3 passes write again");
    }

    // 2. Hard link and symlink are never written through.
    {
        const QString orig = root + QStringLiteral("/outside/hard-orig.txt");
        const QString link = root + QStringLiteral("/hl.txt");
        write(orig, pattern(5000));
        ::link(QFile::encodeName(orig).constData(), QFile::encodeName(link).constData());
        CHECK(Shred::overwrite(link, 1) == Shred::Wipe::HardLink, "overwrite: hard link detected");
        CHECK(read(orig) == pattern(5000), "overwrite: other hard link untouched");
        ::unlink(QFile::encodeName(link).constData());

        const QString keep = root + QStringLiteral("/outside/keep.txt");
        const QString sym = root + QStringLiteral("/sym");
        write(keep, pattern(3000));
        QFile::link(keep, sym);
        CHECK(Shred::overwrite(sym, 1) == Shred::Wipe::Skipped, "overwrite: symlink not opened");
        CHECK(read(keep) == pattern(3000), "overwrite: symlink target untouched");
        ::unlink(QFile::encodeName(sym).constData());
    }

    // 3. Refusals.
    CHECK(!Shred::refusal(QDir::homePath()).isEmpty(), "refuse: home folder");
    CHECK(!Shred::refusal(QStringLiteral("/")).isEmpty(), "refuse: /");
    CHECK(!Shred::refusal(QStringLiteral("/System")).isEmpty(), "refuse: /System");
    CHECK(!Shred::refusal(QStringLiteral("/usr/bin")).isEmpty(), "refuse: /usr/bin");
    CHECK(!Shred::refusal(QStringLiteral("/Volumes")).isEmpty(), "refuse: /Volumes");
    CHECK(Shred::refusal(root + QStringLiteral("/tree")).isEmpty(), "allow: temp tree");

    // 4. The whole job on a tree.
    const QString tree = root + QStringLiteral("/tree");
    const QString keep = root + QStringLiteral("/outside/keep.txt");
    const QString hardOrig = root + QStringLiteral("/outside/hard-orig.txt");
    {
        write(tree + QStringLiteral("/a.txt"), pattern(1234));
        write(tree + QStringLiteral("/Пример файла.doc"), pattern(77));
        write(tree + QStringLiteral("/empty"), {});
        write(tree + QStringLiteral("/sub/b.bin"), pattern(3 * 1024 * 1024 + 17));
        write(tree + QStringLiteral("/sub/deeper/c"), pattern(10));
        write(tree + QStringLiteral("/sub/.hidden"), pattern(10));
        QDir().mkpath(tree + QStringLiteral("/sub/emptydir"));
        QFile::link(keep, tree + QStringLiteral("/link-to-outside"));
        QFile::link(root + QStringLiteral("/outside"), tree + QStringLiteral("/link-to-outside-dir"));
        QFile::link(root + QStringLiteral("/nowhere"), tree + QStringLiteral("/broken-link"));
        ::link(QFile::encodeName(hardOrig).constData(), QFile::encodeName(tree + QStringLiteral("/hard")).constData());
        const QString ro = tree + QStringLiteral("/sub/read-only.txt");
        write(ro, pattern(4096));
        ::chmod(QFile::encodeName(ro).constData(), 0444);
        const QString locked = tree + QStringLiteral("/locked.txt");
        write(locked, pattern(100));
        ::chflags(QFile::encodeName(locked).constData(), UF_IMMUTABLE);
        ::chmod(QFile::encodeName(tree + QStringLiteral("/sub/deeper")).constData(), 0555);
        // Sparse: 2 GiB long, 1 MiB of data. Only the data must be written.
        const QString sparse = tree + QStringLiteral("/sparse.img");
        {
            QFile f(sparse);
            (void)f.open(QIODevice::WriteOnly);
            f.write(pattern(1 << 20));
            f.resize(qint64(2) << 30);
        }

        const Shred::Stats s = Shred::count({tree}, nullptr);
        std::printf("     count: %lld files, %lld folders, %lld bytes, %lld to write\n", s.files, s.folders,
                    s.bytes, s.wipeBytes);
        CHECK(s.folders == 4, "count: folders");
        CHECK(s.files == 13, "count: files and links");
        CHECK(s.wipeBytes < (qint64(64) << 20), "count: sparse holes not counted");

        JobState st;
        Shred::Report rep;
        QElapsedTimer t;
        t.start();
        Shred::run(st, {tree}, 1, rep);
        std::printf("     took %lld ms\n", t.elapsed());
        const auto snap = st.snapshot();
        for (const QString& e : snap.errors)
            std::printf("     error: %s\n", qPrintable(e));
        CHECK(snap.errors.isEmpty(), "run: no errors");
        CHECK(gone(tree), "run: tree is gone");
        CHECK(read(keep) == pattern(3000), "run: symlink target survives untouched");
        CHECK(QFileInfo(root + QStringLiteral("/outside")).isDir(), "run: linked folder survives");
        CHECK(read(hardOrig) == pattern(5000), "run: other hard link survives untouched");
        CHECK(rep.hardLinks.size() == 1, "run: hard link reported");
        CHECK(rep.interrupted.isEmpty(), "run: nothing interrupted");
        const QStringList left = QDir(root).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        CHECK((left == QStringList{QStringLiteral("outside"), QStringLiteral("plain.txt")}),
              "run: no renamed leftovers next to the tree");
    }

    // 5. Cancel half-way through a big file: stops, reports the file, the rest stays.
    {
        const QString dir = root + QStringLiteral("/cancel");
        write(dir + QStringLiteral("/1-big.bin"), pattern(256 << 20));
        write(dir + QStringLiteral("/2-small.txt"), pattern(10));
        JobState st;
        Shred::Report rep;
        std::atomic_bool stop{false};
        std::thread watcher([&] {
            while (!stop) {
                if (st.snapshot().done > (8 << 20)) {
                    st.cancel = true;
                    return;
                }
                std::this_thread::yield();
            }
        });
        bool cancelled = false;
        try {
            Shred::run(st, {dir + QStringLiteral("/1-big.bin"), dir + QStringLiteral("/2-small.txt")}, 1, rep);
        } catch (const Cancelled&) {
            cancelled = true;
        }
        stop = true;
        watcher.join();
        CHECK(cancelled, "cancel: stopped");
        CHECK(rep.interrupted.size() == 1, "cancel: interrupted file reported");
        CHECK(!gone(dir + QStringLiteral("/1-big.bin")), "cancel: interrupted file not deleted");
        CHECK(read(dir + QStringLiteral("/2-small.txt")) == pattern(10), "cancel: next file not touched");
    }

    // Leave nothing behind (the temp dir removes itself; make sure it can).
    ::chmod(QFile::encodeName(root).constData(), 0755);
    std::printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
    return fails ? 1 : 0;
}
