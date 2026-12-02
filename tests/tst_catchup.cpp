// Catch-up from the macOS change journal must give the same sizes as a full scan, and be fast.
// cmake --build build --target tst_catchup && build/tst_catchup [--whole-mac]
#include "LocalBackend.h"
#include "SizeIndex.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <cstdio>

static int fails = 0;
#define CHECK(c, msg) do { if (c) std::printf("ok   %s\n", msg); else { std::printf("FAIL %s\n", msg); ++fails; } } while (0)

static void write(const QString& path, int kb)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(QByteArray(kb * 1024, 'x'));
}

static bool waitFinished(const QString& root, int ms)
{
    bool done = false;
    auto c = QObject::connect(&SizeIndex::instance(), &SizeIndex::finished, [&] {
        if (!SizeIndex::instance().scanning("local", root)) done = true;
    });
    QElapsedTimer t;
    t.start();
    while (!done && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    QObject::disconnect(c);
    return done;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName("FolixTest");
    auto local = std::make_shared<LocalBackend>();
    SizeIndex& idx = SizeIndex::instance();

    if (argc > 1 && QByteArray(argv[1]) == "--whole-mac") {
        QElapsedTimer t;
        t.start();
        idx.ensure(local, "/", true);
        waitFinished("/", 300000);
        std::printf("     full scan of the Mac: %.1f s\n", t.elapsed() / 1000.0);
        QElapsedTimer pause; pause.start();
        while (pause.elapsed() < 4000) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        t.restart();
        idx.update(local, "/");
        const bool ok = waitFinished("/", 300000);
        std::printf("     catch-up of the Mac: %.2f s (%s)\n", t.elapsed() / 1000.0, ok ? "done" : "timeout");
        idx.shutdown();
        return 0;
    }

    QTemporaryDir tmp(QDir::homePath() + "/.folix-catchup-XXXXXX");
    const QString root = tmp.path();
    write(root + "/a/1.bin", 100);
    write(root + "/a/b/2.bin", 200);
    write(root + "/gone/3.bin", 50);
    write(root + "/c/4.bin", 30);

    idx.ensure(local, root, true);
    CHECK(waitFinished(root, 30000), "full scan finished");
    const qint64 before = idx.size("local", root);

    // changes behind Folix's back
    write(root + "/a/b/new.bin", 500);           // file added deep inside
    write(root + "/fresh/x/y.bin", 70);          // whole new folder tree
    QDir(root + "/gone").removeRecursively();    // folder removed
    write(root + "/c/4.bin", 300);               // file grew
    QElapsedTimer pause; pause.start();
    while (pause.elapsed() < 3000) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);

    idx.shutdown();   // stop live updates: only the replay may change the sizes now
    QElapsedTimer t;
    t.start();
    idx.update(local, root);
    CHECK(waitFinished(root, 30000), "catch-up finished");
    std::printf("     catch-up took %.2f s\n", t.elapsed() / 1000.0);

    const SizeMap truth = local->scanTree(root, nullptr, nullptr);
    bool same = true;
    for (auto it = truth.cbegin(); it != truth.cend(); ++it) {
        if (idx.size("local", it.key()) != it.value()) {
            same = false;
            std::printf("     %s: index %lld, disk %lld\n", qPrintable(it.key()), (long long)idx.size("local", it.key()),
                        (long long)it.value());
        }
    }
    CHECK(same, "every folder matches a fresh full scan");
    CHECK(idx.size("local", root + "/gone") == -1, "removed folder is gone from the index");
    CHECK(idx.size("local", root) != before, "total changed");
    std::printf("%s\n", fails ? "SOME TESTS FAILED" : "ALL PASSED");
    return fails;
}
