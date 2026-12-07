// Times a copy the way Folix does it (F5): build/bench_copy <from folder> <to folder>
// Everything inside <from folder> is copied into <to folder>.
#include "JobDialog.h"
#include "LocalBackend.h"
#include "Operations.h"

#include <QApplication>
#include <QElapsedTimer>
#include <cstdio>
#include <thread>

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    if (argc < 3) {
        std::fprintf(stderr, "usage: bench_copy <from folder> <to folder> [--move]\n");
        return 2;
    }
    auto local = std::make_shared<LocalBackend>();
    TransferRequest r;
    r.src = local;
    r.dst = local;
    r.srcDir = QString::fromLocal8Bit(argv[1]);
    r.dstDir = QString::fromLocal8Bit(argv[2]);
    r.move = argc > 3 && QByteArray(argv[3]) == "--move";
    r.items = local->list(r.srcDir);
    JobState st;
    QElapsedTimer t;
    t.start();
    std::thread canceller;
    if (qEnvironmentVariableIsSet("FOLIX_CANCEL_MS")) {   // press "Отмена" after this many ms
        canceller = std::thread([&st] {
            std::this_thread::sleep_for(std::chrono::milliseconds(qEnvironmentVariableIntValue("FOLIX_CANCEL_MS")));
            st.cancel = true;
        });
    }
    try {
        runTransfer(st, r);
    } catch (const Cancelled&) {
        std::printf("cancelled after %.2f s\n", t.elapsed() / 1000.0);
    }
    if (canceller.joinable())
        canceller.join();
    const auto s = st.snapshot();
    std::printf("%.2f s, %.0f MB, %lld errors\n", t.elapsed() / 1000.0, s.total / 1e6, (long long)s.errors.size());
    for (const QString& e : s.errors.mid(0, 5))
        std::printf("  %s\n", qPrintable(e));
    return s.errors.isEmpty() ? 0 : 1;
}
