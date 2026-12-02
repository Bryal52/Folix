// Times the folder-size scan: build/bench_scan [root]   (default: the whole Mac, "/")
#include "LocalBackend.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <cstdio>

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QString root = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("/");
    LocalBackend local;
    qint64 files = 0;
    QElapsedTimer t;
    t.start();
    SizeMap m;
    if (argc > 2 && QByteArray(argv[2]) == "--by-folder") {
        // top-level folders one after another, as the analysis window shows them
        qint64 own = 0;
        QStringList subs;
        local.readFolder(root, &own, &subs);
        SizeMap all;
        all.insert(root, own);
        for (const QString& s : subs) {
            const QString child = joinPath(root, s);
            if (local.skipInScan(child))
                continue;
            qint64 n = 0;
            const SizeMap part = local.scanTree(child, nullptr, [&](qint64 x) { n = x; });
            files += n;
            all.insert(part);
            all[root] += part.value(child);
            std::printf("  %-14s %8.2f s\n", qPrintable(s), t.elapsed() / 1000.0);
        }
        m = all;
    } else {
        m = local.scanTree(root, nullptr, [&](qint64 n) { files = n; });
    }
    std::printf("%s: %lld files, %lld folders, %.1f GB in %.2f s\n", qPrintable(root), (long long)files,
                (long long)m.size(), m.value(root) / 1e9, t.elapsed() / 1000.0);
    if (qEnvironmentVariableIsSet("FOLIX_DUMP")) {   // every folder and its size, for comparing scans
        QFile f(qEnvironmentVariable("FOLIX_DUMP"));
        if (f.open(QIODevice::WriteOnly)) {
            QStringList keys = m.keys();
            keys.sort();
            for (const QString& k : keys)
                f.write((k + QLatin1Char('\t') + QString::number(m.value(k)) + QLatin1Char('\n')).toUtf8());
        }
    }
    return 0;
}
