#pragma once

#include <QList>
#include <QString>

// Health of one physical disk, as the disk itself reports it (NVMe SMART / Health log).
// Numbers are -1 when the disk does not report them.
struct DiskHealthInfo {
    QString model;
    QString serial;
    QString firmware;
    QString interconnect;     // "Apple Fabric", "USB", "PCI-Express", "SATA", "NVMe"…
    QString device;           // disk0 or PhysicalDrive0
    bool internal = false;
    qint64 capacity = -1;     // bytes

    bool hasHealth = false;   // the SMART / Health log was read
    QString note;             // why there is no health data

    int percentUsed = -1;     // wear, may go past 100
    bool hasTemperature = false;
    int temperature = 0;      // °C
    int availableSpare = -1;  // %
    int spareThreshold = -1;  // %
    int criticalWarning = -1; // NVMe bits: 0 spare, 1 temperature, 2 reliability, 3 read-only, 4 backup
    qint64 powerOnHours = -1;
    qint64 powerCycles = -1;
    qint64 unsafeShutdowns = -1;
    qint64 mediaErrors = -1;
    double bytesRead = -1;
    double bytesWritten = -1;
};

namespace DiskHealthReader {

// Every physical disk of the computer, internal first. Slow-ish (talks to the drives): call off the UI thread.
QList<DiskHealthInfo> readAll();

// Fills the health fields from a raw 512-byte NVMe SMART / Health log page (log 02h).
void parseNvmeLog(DiskHealthInfo& d, const unsigned char* log);

}
