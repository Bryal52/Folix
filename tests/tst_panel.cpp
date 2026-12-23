// Folders opened from memory: shown at once, then brought up to date without losing the user's place.
// cmake --build build --target tst_panel && build/tst_panel
#include "FileModel.h"
#include "FilePanel.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QTreeView>

#include <cstdio>

static int fails = 0;
#define CHECK(c, msg) do { if (c) std::printf("ok   %s\n", msg); else { std::printf("FAIL %s\n", msg); ++fails; } } while (0)

static void write(const QString& path, const QByteArray& data = "x")
{
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(data);
}

static void run(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("FolixBench"));
    QTemporaryDir tmp;
    const QString a = tmp.path() + QStringLiteral("/a"), b = tmp.path() + QStringLiteral("/b");
    QDir().mkpath(a);
    QDir().mkpath(b);
    for (int i = 0; i < 3000; ++i)
        write(a + QStringLiteral("/f%1").arg(i, 4, 10, QLatin1Char('0')));

    FilePanel panel;
    panel.resize(600, 500);
    panel.show();
    panel.setLocation(QStringLiteral("mac:/"), a, false);
    run(400);
    auto* view = qobject_cast<QTreeView*>(panel.view());
    auto* model = qobject_cast<FileModel*>(view->model());
    CHECK(model->entries().size() == 3000, "first opening");

    panel.navigate(b, {}, false);
    run(300);
    CHECK(panel.dir() == b && model->entries().isEmpty(), "another folder");

    // Changed while it was closed: the old list comes first, the new one right after it.
    QFile::remove(a + QStringLiteral("/f0005"));
    write(a + QStringLiteral("/f0001"), "longer");
    write(a + QStringLiteral("/new"));
    int resets = 0;
    QList<qsizetype> seen;
    QObject::connect(model, &QAbstractItemModel::modelReset, &app, [&] {
        ++resets;
        seen << model->entries().size();
        if (resets == 1)   // the user is quicker than the disk
            QTimer::singleShot(0, &app, [&] {
                view->selectionModel()->clear();
                for (const char* n : {"f0100", "f0101"})
                    view->selectionModel()->select(model->index(model->rowOfName(QLatin1String(n)), 0),
                                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
            });
    });
    panel.navigate(a, {}, false);
    run(400);
    CHECK(resets == 2 && seen.value(0) == 3000, "shown from memory, then brought up to date");
    CHECK(!model->contains(QStringLiteral("f0005")) && model->contains(QStringLiteral("new")), "names are current");
    CHECK(model->entryAt(model->rowOfName(QStringLiteral("f0001"))).size == 6, "sizes are current");

    // Nothing changed: one appearance only.
    panel.navigate(b, {}, false);
    run(300);
    resets = 100;
    panel.navigate(a, {}, false);
    run(400);
    CHECK(resets == 101, "unchanged folder is not drawn twice");
    CHECK(panel.dir() == a, "right folder");

    // Selection survives the update.
    panel.navigate(b, {}, false);
    run(300);
    write(a + QStringLiteral("/new2"));
    resets = 0;
    panel.navigate(a, {}, false);
    run(400);
    QStringList chosen;
    for (const Entry& e : panel.selectedEntries())
        chosen << e.name;
    chosen.sort();
    std::printf("     selected: %s\n", qPrintable(chosen.join(QLatin1Char(' '))));
    CHECK(chosen == QStringList({QStringLiteral("f0100"), QStringLiteral("f0101")}), "selection survives the update");

    // A name asked for that memory does not know yet.
    panel.navigate(b, {}, false);
    run(300);
    write(a + QStringLiteral("/newest"));
    resets = 50;
    panel.navigate(a, QStringLiteral("newest"), false);
    run(400);
    CHECK(panel.hasCurrent() && panel.currentEntry().name == QLatin1String("newest"), "a new file is selected");

    // Deleted meanwhile: back to where the user was.
    panel.navigate(b, {}, false);
    run(300);
    QDir(a).removeRecursively();
    panel.navigate(a, {}, false);
    run(500);
    CHECK(panel.dir() == b, "a vanished folder leads back");
    std::printf("%s\n", fails ? "FAILED" : "all passed");
    return fails;
}
