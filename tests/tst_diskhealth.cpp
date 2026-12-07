// Prints what "Износ диска" reads for every disk: build/tst_diskhealth
#include "DiskHealthReader.h"

#include <QList>
#include <QString>

#include <cstdio>

int main()
{
    const QList<DiskHealthInfo> disks = DiskHealthReader::readAll();
    for (const DiskHealthInfo& d : disks) {
        std::printf("%s  %s  %s  %s\n", qPrintable(d.device), qPrintable(d.model), qPrintable(d.interconnect),
                    d.internal ? "internal" : "external");
        std::printf("  serial %s, firmware %s, capacity %lld bytes\n", qPrintable(d.serial), qPrintable(d.firmware),
                    static_cast<long long>(d.capacity));
        if (!d.hasHealth) {
            std::printf("  no health data: %s\n", qPrintable(d.note));
            continue;
        }
        std::printf("  percentage used %d %%, critical warning 0x%x\n", d.percentUsed, unsigned(d.criticalWarning));
        if (d.hasTemperature)
            std::printf("  temperature %d C\n", d.temperature);
        std::printf("  available spare %d %% (threshold %d %%)\n", d.availableSpare, d.spareThreshold);
        std::printf("  power on hours %lld, power cycles %lld, unsafe shutdowns %lld, media errors %lld\n",
                    static_cast<long long>(d.powerOnHours), static_cast<long long>(d.powerCycles),
                    static_cast<long long>(d.unsafeShutdowns), static_cast<long long>(d.mediaErrors));
        std::printf("  written %.2f TB, read %.2f TB\n", d.bytesWritten / 1e12, d.bytesRead / 1e12);
    }
    return 0;
}
