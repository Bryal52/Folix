// Catch-up from the macOS change journal must give the same sizes as a full scan, and be fast.
// cmake --build build --target tst_catchup && build/tst_catchup [--whole-mac]
#include "LocalBackend.h"
#include "SizeIndex.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <cstdio>

// The same disk as a device: nobody but Folix reports changes there.
struct Device : LocalBackend {
    QString id() const override { return QStringLiteral("test-device"); }
    DeviceKind kind() const override { return DeviceKind::Android; }
    bool isLocal() const override { return false; }
};

static int fails = 0;
#define CHECK(c, msg) do { if (c) std::printf("ok   %s\n", msg); else { std::printf("FAIL %s\n", msg); ++fails; } } while (0)

static void write(const QString& path, int kb)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(QByteArray(kb * 1024, 'x'));
}

static bool waitFinished(const QString& root, int ms, const QString& id = "local")
{
    bool done = false;
    auto c = QObject::connect(&SizeIndex::instance(), &SizeIndex::finished, [&] {
        if (!SizeIndex::instance().scanning(id, root)) done = true;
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
    // Live updates: random changes, first noticed by the system, then reported by Folix itself.
    QTemporaryDir liveTmp(QDir::homePath() + "/.folix-live-XXXXXX");
    const QString live = liveTmp.path();
    QRandomGenerator rnd(argc > 1 ? QByteArray(argv[1]).toUInt() : 2026);
    QStringList folders{live};
    for (int i = 0; i < 300; ++i) {
        folders << folders[rnd.bounded(folders.size())] + QStringLiteral("/d%1").arg(i);
        write(folders.last() + "/f", rnd.bounded(1, 40));
    }
    QString id = "local";
    BackendPtr where = local;
    auto matches = [&] {
        const SizeMap disk = local->scanTree(live, nullptr, nullptr);
        int wrong = 0;
        for (auto it = disk.cbegin(); it != disk.cend(); ++it)
            wrong += idx.size(id, it.key()) != it.value();
        for (const QString& f : std::as_const(folders))
            wrong += !disk.contains(f) && idx.size(id, f) != -1;
        return wrong;
    };
    auto settle = [&](int ms) {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < ms && (t.elapsed() < 200 || matches() > 0))
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        return matches();
    };
    idx.ensure(local, live, true);
    CHECK(waitFinished(live, 30000) && matches() == 0, "live: first scan");
    for (int round = 0; round < 24; ++round) {
        const bool own = round >= 8;   // from here on without the system's messages
        if (round == 8) {
            where = std::make_shared<Device>();
            id = where->id();
            idx.ensure(where, live, true);
            CHECK(waitFinished(live, 30000, id) && matches() == 0, "live: device scan");
        }
        QStringList touched;
        for (int k = 0; k < 6; ++k) {
            const QString dir = folders[rnd.bounded(folders.size())];
            if (!QFileInfo(dir).isDir())
                continue;
            QStringList made;   // new folders are named, as after copying
            switch (rnd.bounded(4)) {
            case 0:
                write(dir + QStringLiteral("/n%1").arg(rnd.bounded(5)), rnd.bounded(1, 200));
                touched << dir;
                break;
            case 1:
                if (dir != live) {
                    QDir(dir).removeRecursively();
                    touched << QFileInfo(dir).path();
                }
                break;
            case 2: {
                const QString fresh = dir + QStringLiteral("/new%1-%2").arg(round).arg(k);
                write(fresh + "/in/deep", rnd.bounded(1, 90));
                folders << fresh << fresh + "/in";
                made << QFileInfo(fresh).fileName();
                touched << dir;
                break;
            }
            case 3: {
                const QString to = QFileInfo(dir).path() + QStringLiteral("/moved%1-%2").arg(round).arg(k);
                if (dir != live && QDir().rename(dir, to)) {
                    if (own)
                        idx.rename(id, dir, to);
                    folders << to;
                    touched << QFileInfo(dir).path();
                }
                break;
            }
            }
            if (own && !touched.isEmpty())   // reported after every step, as the window does
                idx.refresh(where, touched.takeLast(), made);
        }
        const int wrong = settle(8000);
        if (wrong)
            std::printf("     round %d: %d folders wrong\n", round, wrong);
        CHECK(wrong == 0, own ? "live: own changes" : "live: noticed changes");
    }
    idx.shutdown();
    std::printf("%s\n", fails ? "SOME TESTS FAILED" : "ALL PASSED");
    return fails;
}
