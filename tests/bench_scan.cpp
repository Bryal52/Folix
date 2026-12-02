// Times the folder-size scan: build/bench_scan [root]   (default: the whole Mac, "/")
#include "LocalBackend.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <cstdio>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QString root = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("/");
    LocalBackend local;
    qint64 files = 0;
    QElapsedTimer t;
    t.start();
    const SizeMap m = local.scanTree(root, nullptr, [&](qint64 n) { files = n; });
    std::printf("%s: %lld files, %lld folders, %.1f GB in %.2f s\n", qPrintable(root), (long long)files,
                (long long)m.size(), m.value(root) / 1e9, t.elapsed() / 1000.0);
    return 0;
}
