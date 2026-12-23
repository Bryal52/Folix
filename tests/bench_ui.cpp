// Times what the user waits for: opening folders, sorting, selecting, device list, sizes, deleting.
// cmake --build build --target bench_ui && build/bench_ui <big flat folder> <folder tree>
#include "Devices.h"
#include "FileModel.h"
#include "FilePanel.h"
#include "LocalBackend.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHeaderView>
#include <QTimer>
#include <QTreeView>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <functional>
#include <vector>

static double threadCpuMs()
{
#ifdef Q_OS_WIN
    return 0;
#else
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
#endif
}

// Median of several runs: wall time, and how long the interface itself was busy.
static void measure(const char* name, int runs, const std::function<void()>& fn)
{
    std::vector<double> wall, cpu;
    for (int i = 0; i < runs; ++i) {
        const double c = threadCpuMs();
        QElapsedTimer t;
        t.start();
        fn();
        wall.push_back(t.nsecsElapsed() / 1e6);
        cpu.push_back(threadCpuMs() - c);
    }
    std::sort(wall.begin(), wall.end());
    std::sort(cpu.begin(), cpu.end());
    std::printf("%-34s %9.2f ms   ui %9.2f ms\n", name, wall[wall.size() / 2], cpu[cpu.size() / 2]);
    std::fflush(stdout);
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("FolixBench"));
    QApplication::setOrganizationName(QStringLiteral("FolixBench"));
    if (argc < 3)
        return 2;
    const QString flat = QString::fromLocal8Bit(argv[1]);
    const QString tree = QString::fromLocal8Bit(argv[2]);

    LocalBackend local;
    qsizetype count = 0;
    measure("list: big folder", 9, [&] { count = local.list(flat).size(); });
    std::printf("  (%lld entries)\n", (long long)count);
    measure("list: /usr/bin", 15, [&] { local.list(QStringLiteral("/usr/bin")); });
    measure("dirSize: tree", 7, [&] { local.dirSize(tree, nullptr); });
    measure("device list (choices)", 9, [&] { Devices::instance().choices(); });

    FilePanel panel;
    panel.resize(700, 800);
    panel.show();
    auto wait = [&](const std::function<void()>& go) {
        QEventLoop loop;
        const auto c = QObject::connect(&panel, &FilePanel::locationChanged, &loop, &QEventLoop::quit);
        go();
        loop.exec();
        QObject::disconnect(c);
        panel.grab();   // what a repaint costs is part of opening
    };
    const QString small = QStringLiteral("/usr/share");
    wait([&] { panel.setLocation(QStringLiteral("mac:") + small, small, false); });
    measure("switch place (combo)", 9, [&] { wait([&] { panel.setLocation(QStringLiteral("mac:") + small, small, false); }); });
    measure("open small folder", 15, [&] { wait([&] { panel.navigate(small, {}, false); }); });
    measure("open big folder", 9, [&] { wait([&] { panel.navigate(flat, {}, false); }); });
    QTreeView* v = panel.view();
    for (int col : {1, 2, 3, 0}) {
        const char* names[] = {"sort by name", "sort by type", "sort by size", "sort by date"};
        int flip = 0;
        measure(names[col], 5, [&] {
            v->sortByColumn(col, (flip++ % 2) ? Qt::AscendingOrder : Qt::DescendingOrder);
            panel.grab();
        });
    }
    v->sortByColumn(0, Qt::AscendingOrder);
    int hidden = 0;
    measure("toggle hidden files", 6, [&] { panel.setShowHidden(hidden++ % 2 == 0); });
    panel.setShowHidden(false);
    measure("arrow down x50", 5, [&] {
        for (int i = 1; i <= 50; ++i)
            v->setCurrentIndex(v->model()->index(i, 0));
    });
    measure("select all", 5, [&] { v->clearSelection(); v->selectAll(); });
    measure("scroll a page x20", 5, [&] {
        for (int i = 0; i < 20; ++i) {
            v->scrollTo(v->model()->index(i * 40, 0), QAbstractItemView::PositionAtTop);
            panel.grab();
        }
    });
    std::_Exit(0);
}
