// Times the folder-size index with as many folders as a real Mac has, and the start of the window.
//   bench_index start          window + both panels ready
//   bench_index fill|load      scan result saved / loaded from disk, then one changed folder refreshed
#include "Backend.h"
#include "FilePanel.h"
#include "MainWindow.h"
#include "SecureStore.h"
#include "SizeIndex.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QSettings>
#include <QThread>
#include <QTimer>

#include <cstdio>
#include <ctime>

static double cpuMs(clockid_t id)
{
    timespec t;
    clock_gettime(id, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

class FakeDisk : public Backend {
public:
    QString id() const override { return QStringLiteral("fake"); }
    DeviceKind kind() const override { return DeviceKind::Other; }
    QString title() const override { return QStringLiteral("fake"); }
    QString homePath() const override { return QStringLiteral("/fake"); }
    QList<Entry> list(const QString& dir) override
    {
        QList<Entry> out;
        for (int i = 0; dir.count(QLatin1Char('/')) < 5 && i < 25; ++i) {
            Entry e;
            e.name = QStringLiteral("com.example.folder-%1").arg(i);
            e.isDir = true;
            out << e;
        }
        Entry f;
        f.name = QStringLiteral("file");
        f.size = 1000 + ++m_calls;
        out << f;
        return out;
    }
    SizeMap scanTree(const QString& root, const std::atomic_bool*, const ScanProgress&) override
    {
        SizeMap own;
        std::function<void(const QString&)> walk = [&](const QString& d) {
            own.insert(d, 4096);
            for (int i = 0; d.count(QLatin1Char('/')) < 5 && i < 25; ++i)
                walk(d + QStringLiteral("/com.example.folder-%1").arg(i));
        };
        walk(root);
        return aggregateSizes(root, own);
    }
    void mkdir(const QString&) override {}
    void removeFile(const QString&) override {}
    void removeDir(const QString&) override {}
    void rename(const QString&, const QString&) override {}
    void download(const QString&, const QString&, const Progress&, bool) override {}
    void upload(const QString&, const QString&, const Progress&, qint64, qint64) override {}
    QByteArray read(const QString&, qint64) override { return {}; }
    int m_calls = 0;
};

int main(int argc, char** argv)
{
    if (qEnvironmentVariableIsSet("BENCH_WAIT"))   // time to attach a profiler
        QThread::msleep(1500);
    QElapsedTimer t;
    t.start();
    // With real Mac fonts and widgets, but the window is only painted into a picture, never shown.
    if (!qEnvironmentVariableIsSet("BENCH_COCOA"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("FolixBench"));
    QApplication::setOrganizationName(QStringLiteral("FolixBench"));
    const QByteArray mode = argc > 1 ? argv[1] : "";
    if (mode == "start") {
        QSettings().setValue(QStringLiteral("fullDiskAccess/dontAsk"), true);
        const double app0 = t.nsecsElapsed() / 1e6;
        MainWindow w;
        const double built = t.nsecsElapsed() / 1e6;
        w.grab();
        const double shown = t.nsecsElapsed() / 1e6;
        int ready = 0;
        QEventLoop loop;
        for (FilePanel* p : w.findChildren<FilePanel*>())
            QObject::connect(p, &FilePanel::locationChanged, &loop, [&] { if (++ready == 2) loop.quit(); });
        loop.exec();
        std::printf("start: Qt %.1f, window %.1f, first picture %.1f, panels ready %.1f ms\n", app0, built - app0,
                    shown - built, t.nsecsElapsed() / 1e6 - shown);
        std::fflush(stdout);
        std::_Exit(0);
    }
    auto disk = std::make_shared<FakeDisk>();
    SizeIndex& index = SizeIndex::instance();
    QEventLoop loop;
    auto once = [&](auto signal, const char* name, auto go) {
        const auto c = QObject::connect(&index, signal, &loop, [&] { loop.quit(); });
        const double ui = cpuMs(CLOCK_THREAD_CPUTIME_ID), all = cpuMs(CLOCK_PROCESS_CPUTIME_ID);
        QElapsedTimer e;
        e.start();
        go();
        loop.exec();
        QObject::disconnect(c);
        std::printf("%-28s %8.1f ms   ui %7.1f ms   cpu %8.1f ms\n", name, e.nsecsElapsed() / 1e6,
                    cpuMs(CLOCK_THREAD_CPUTIME_ID) - ui, cpuMs(CLOCK_PROCESS_CPUTIME_ID) - all);
        std::fflush(stdout);
    };
    once(&SizeIndex::finished, mode == "fill" ? "scan (fake)" : "load saved sizes",
         [&] { index.ensure(disk, QStringLiteral("/fake")); });
    if (mode == "fill") {
        const double all = cpuMs(CLOCK_PROCESS_CPUTIME_ID);
        const QDir dir(SecureStore::directory());
        QElapsedTimer e;
        e.start();
        while (dir.entryInfoList({QStringLiteral("*.bin")}, QDir::Files).isEmpty()) {
            QCoreApplication::processEvents();
            QThread::msleep(5);
        }
        std::printf("%-28s %8.1f ms   cpu %8.1f ms   %.1f MB\n", "save sizes", e.nsecsElapsed() / 1e6,
                    cpuMs(CLOCK_PROCESS_CPUTIME_ID) - all,
                    dir.entryInfoList({QStringLiteral("*.bin")}, QDir::Files).first().size() / 1e6);
    } else {
        const QString d = QStringLiteral("/fake/com.example.folder-3/com.example.folder-7/com.example.folder-9");
        for (int i = 0; i < 3; ++i)
            once(&SizeIndex::changed, "one changed folder", [&] { index.refresh(disk, d); });
        once(&SizeIndex::changed, "100 changed folders", [&] {
            for (int i = 0; i < 25; ++i)
                for (int j = 0; j < 4; ++j)
                    index.refresh(disk, QStringLiteral("/fake/com.example.folder-%1/com.example.folder-%2").arg(i).arg(j));
            // last one of the batch
            const QString last = QStringLiteral("/fake/com.example.folder-24/com.example.folder-3");
            const qint64 before = index.size(QStringLiteral("fake"), last);
            while (index.size(QStringLiteral("fake"), last) == before)
                QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
            QTimer::singleShot(0, &loop, &QEventLoop::quit);
        });
    }
    std::fflush(stdout);
    std::_Exit(0);
}
