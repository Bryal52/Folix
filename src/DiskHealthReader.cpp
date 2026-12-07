#include "DiskHealthReader.h"

#include <QList>
#include <QString>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef Q_OS_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/nvme/NVMeSMARTLibExternal.h>
#endif

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

uint64_t le64(const unsigned char* p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

// A 128-bit NVMe counter; the upper half is zero for any real disk.
double le128(const unsigned char* p)
{
    return double(le64(p)) + double(le64(p + 8)) * 18446744073709551616.0;
}

qint64 counter(const unsigned char* p)
{
    const uint64_t v = le64(p);
    return le64(p + 8) != 0 || v > uint64_t(INT64_MAX) ? INT64_MAX : qint64(v);
}

void sortDisks(QList<DiskHealthInfo>& disks)
{
    std::stable_sort(disks.begin(), disks.end(), [](const DiskHealthInfo& a, const DiskHealthInfo& b) {
        if (a.internal != b.internal)
            return a.internal;
        if (a.device.size() != b.device.size())
            return a.device.size() < b.device.size();   // disk2 before disk10
        return a.device < b.device;
    });
}

} // namespace

void DiskHealthReader::parseNvmeLog(DiskHealthInfo& d, const unsigned char* log)
{
    // NVM Express base specification, "SMART / Health Information (Log Identifier 02h)".
    d.hasHealth = true;
    d.criticalWarning = log[0];
    const int kelvin = log[1] | (log[2] << 8);
    d.hasTemperature = kelvin > 0;
    d.temperature = kelvin - 273;
    d.availableSpare = log[3];
    d.spareThreshold = log[4];
    d.percentUsed = log[5];
    // Data units are thousands of 512-byte blocks.
    d.bytesRead = le128(log + 32) * 512000.0;
    d.bytesWritten = le128(log + 48) * 512000.0;
    d.powerCycles = counter(log + 112);
    d.powerOnHours = counter(log + 128);
    d.unsafeShutdowns = counter(log + 144);
    d.mediaErrors = counter(log + 160);
}

#ifdef Q_OS_MACOS

namespace {

static_assert(sizeof(NVMeSMARTData) == 512, "NVMe SMART log is 512 bytes");

QString dictString(CFDictionaryRef dict, const char* key)
{
    if (!dict)
        return {};
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    const CFTypeRef v = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID())
        return {};
    return QString::fromCFString(static_cast<CFStringRef>(v)).trimmed();
}

CFTypeRef property(io_registry_entry_t e, const char* key)
{
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    const CFTypeRef v = IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    return v;
}

CFDictionaryRef dictProperty(io_registry_entry_t e, const char* key)
{
    const CFTypeRef v = property(e, key);
    if (v && CFGetTypeID(v) != CFDictionaryGetTypeID()) {
        CFRelease(v);
        return nullptr;
    }
    return static_cast<CFDictionaryRef>(v);
}

QString stringProperty(io_registry_entry_t e, const char* key)
{
    const CFTypeRef v = property(e, key);
    QString s;
    if (v && CFGetTypeID(v) == CFStringGetTypeID())
        s = QString::fromCFString(static_cast<CFStringRef>(v)).trimmed();
    if (v)
        CFRelease(v);
    return s;
}

bool boolProperty(io_registry_entry_t e, const char* key)
{
    const CFTypeRef v = property(e, key);
    const bool yes = v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(static_cast<CFBooleanRef>(v));
    if (v)
        CFRelease(v);
    return yes;
}

qint64 numberProperty(io_registry_entry_t e, const char* key)
{
    const CFTypeRef v = property(e, key);
    long long n = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberLongLongType, &n);
    if (v)
        CFRelease(v);
    return n;
}

// The whole-disk media (disk0) under a storage device: its BSD name and size.
bool findWholeMedia(io_service_t dev, QString* bsd, qint64* size)
{
    io_iterator_t it = 0;
    if (IORegistryEntryCreateIterator(dev, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS)
        return false;
    bool found = false;
    io_registry_entry_t e;
    while (!found && (e = IOIteratorNext(it))) {
        if (IOObjectConformsTo(e, "IOMedia") && boolProperty(e, "Whole")) {
            *bsd = stringProperty(e, "BSD Name");
            *size = numberProperty(e, "Size");
            found = !bsd->isEmpty();
        }
        IOObjectRelease(e);
    }
    IOObjectRelease(it);
    return found;
}

// The NVMe SMART / Health log through Apple's NVMe SMART user client (no root needed), as smartmontools does.
bool readNvmeSmart(io_service_t dev, DiskHealthInfo& d)
{
    io_registry_entry_t e = dev;
    IOObjectRetain(e);
    while (e && !boolProperty(e, kIOPropertyNVMeSMARTCapableKey)) {
        io_registry_entry_t parent = 0;
        const kern_return_t kr = IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent);
        IOObjectRelease(e);
        e = kr == KERN_SUCCESS ? parent : 0;
    }
    if (!e)
        return false;

    IOCFPlugInInterface** plugin = nullptr;
    SInt32 score = 0;
    const IOReturn r = IOCreatePlugInInterfaceForService(e, kIONVMeSMARTUserClientTypeID, kIOCFPlugInInterfaceID,
                                                         &plugin, &score);
    IOObjectRelease(e);
    if (r != kIOReturnSuccess || !plugin) {
        d.note = QStringLiteral("macOS не дала открыть SMART этого диска (код 0x%1).").arg(uint(r), 0, 16);
        return false;
    }
    IONVMeSMARTInterface** smart = nullptr;
    const HRESULT hr = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIONVMeSMARTInterfaceID),
                                                 reinterpret_cast<LPVOID*>(&smart));
    bool ok = false;
    if (hr == S_OK && smart) {
        NVMeSMARTData data;
        std::memset(&data, 0, sizeof data);
        const IOReturn rr = (*smart)->SMARTReadData(smart, &data);
        if (rr == kIOReturnSuccess) {
            DiskHealthReader::parseNvmeLog(d, reinterpret_cast<const unsigned char*>(&data));
            ok = true;
        } else {
            d.note = QStringLiteral("Диск не отдал журнал SMART (код 0x%1).").arg(uint(rr), 0, 16);
        }
        (*smart)->Release(smart);
    }
    IODestroyPlugInInterface(plugin);
    return ok;
}

QList<DiskHealthInfo> readMac()
{
    QList<DiskHealthInfo> out;
    io_iterator_t it = 0;
    // 0 is the default main port (kIOMainPortDefault needs macOS 12, kIOMasterPortDefault is deprecated).
    if (IOServiceGetMatchingServices(0, IOServiceMatching("IOBlockStorageDevice"), &it) != KERN_SUCCESS)
        return out;
    io_service_t dev;
    while ((dev = IOIteratorNext(it))) {
        DiskHealthInfo d;
        CFDictionaryRef proto = dictProperty(dev, "Protocol Characteristics");
        d.interconnect = dictString(proto, "Physical Interconnect");
        d.internal = dictString(proto, "Physical Interconnect Location") == QLatin1String("Internal");
        if (proto)
            CFRelease(proto);
        if (d.interconnect == QLatin1String("Virtual Interface") || !findWholeMedia(dev, &d.device, &d.capacity)) {
            IOObjectRelease(dev);   // disk images, empty card readers
            continue;
        }
        CFDictionaryRef chars = dictProperty(dev, "Device Characteristics");
        const QString vendor = dictString(chars, "Vendor Name");
        d.model = dictString(chars, "Product Name");
        if (!vendor.isEmpty() && !d.model.startsWith(vendor, Qt::CaseInsensitive))
            d.model = vendor + QLatin1Char(' ') + d.model;
        d.serial = dictString(chars, "Serial Number");
        d.firmware = dictString(chars, "Product Revision Level");
        if (chars)
            CFRelease(chars);

        if (!readNvmeSmart(dev, d) && d.note.isEmpty()) {
            if (d.interconnect == QLatin1String("USB"))
                d.note = QStringLiteral("Диск подключён по USB, а USB-переходники обычно не передают данные SMART.");
            else if (d.interconnect == QLatin1String("Secure Digital"))
                d.note = QStringLiteral("Карты памяти не ведут учёт износа.");
            else
                d.note = QStringLiteral("На Mac износ можно прочитать только у NVMe-дисков.");
        }
        out.append(d);
        IOObjectRelease(dev);
    }
    IOObjectRelease(it);
    return out;
}

} // namespace

#endif // Q_OS_MACOS

#ifdef Q_OS_WIN

namespace {

// Our own copies of the winioctl.h structures and codes (not every MinGW header has the NVMe ones).
constexpr DWORD kIoctlStorageQueryProperty = 0x002D1400;    // IOCTL_STORAGE_QUERY_PROPERTY
constexpr DWORD kIoctlDiskGetDriveGeometryEx = 0x000700A0;  // IOCTL_DISK_GET_DRIVE_GEOMETRY_EX
constexpr DWORD kStorageDeviceProperty = 0;
constexpr DWORD kStorageDeviceProtocolSpecificProperty = 50;
constexpr DWORD kPropertyStandardQuery = 0;
constexpr DWORD kProtocolTypeNvme = 3;
constexpr DWORD kNvmeDataTypeLogPage = 2;
constexpr DWORD kNvmeLogHealthInfo = 2;
constexpr DWORD kNvmeLogSize = 512;

struct FxPropertyQuery {          // STORAGE_PROPERTY_QUERY without AdditionalParameters
    DWORD propertyId;
    DWORD queryType;
};

struct FxProtocolData {           // STORAGE_PROTOCOL_SPECIFIC_DATA
    DWORD protocolType;
    DWORD dataType;
    DWORD requestValue;
    DWORD requestSubValue;
    DWORD dataOffset;
    DWORD dataLength;
    DWORD fixedReturnData;
    DWORD requestSubValue2;
    DWORD requestSubValue3;
    DWORD requestSubValue4;
};

struct FxProtocolDescriptor {     // STORAGE_PROTOCOL_DATA_DESCRIPTOR
    DWORD version;
    DWORD size;
    FxProtocolData data;
};

struct FxDeviceDescriptor {       // STORAGE_DEVICE_DESCRIPTOR
    DWORD version;
    DWORD size;
    BYTE deviceType;
    BYTE deviceTypeModifier;
    BYTE removableMedia;
    BYTE commandQueueing;
    DWORD vendorIdOffset;
    DWORD productIdOffset;
    DWORD productRevisionOffset;
    DWORD serialNumberOffset;
    DWORD busType;
    DWORD rawPropertiesLength;
};

static_assert(sizeof(FxPropertyQuery) == 8, "STORAGE_PROPERTY_QUERY header");
static_assert(sizeof(FxProtocolData) == 40, "STORAGE_PROTOCOL_SPECIFIC_DATA");
static_assert(sizeof(FxProtocolDescriptor) == 48, "STORAGE_PROTOCOL_DATA_DESCRIPTOR");
static_assert(sizeof(FxDeviceDescriptor) == 36, "STORAGE_DEVICE_DESCRIPTOR header");

HANDLE openDrive(int n, DWORD access)
{
    const std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(n);
    return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}

QString descriptorString(const unsigned char* buf, DWORD bufSize, DWORD offset)
{
    if (offset == 0 || offset >= bufSize)
        return {};
    DWORD end = offset;
    while (end < bufSize && buf[end] != 0)
        ++end;
    return QString::fromLatin1(reinterpret_cast<const char*>(buf + offset), int(end - offset)).trimmed();
}

QString busName(DWORD bus)
{
    switch (bus) {
    case 1: return QStringLiteral("SCSI");
    case 3: return QStringLiteral("ATA");
    case 7: return QStringLiteral("USB");
    case 8: return QStringLiteral("RAID");
    case 10: return QStringLiteral("SAS");
    case 11: return QStringLiteral("SATA");
    case 12: return QStringLiteral("SD");
    case 13: return QStringLiteral("MMC");
    case 17: return QStringLiteral("NVMe");
    case 19: return QStringLiteral("UFS");
    default: return QStringLiteral("другой");
    }
}

bool readNvmeLog(HANDLE h, DiskHealthInfo& d)
{
    unsigned char buf[sizeof(FxPropertyQuery) + sizeof(FxProtocolData) + kNvmeLogSize];
    std::memset(buf, 0, sizeof buf);
    FxPropertyQuery q{kStorageDeviceProtocolSpecificProperty, kPropertyStandardQuery};
    FxProtocolData p{};
    p.protocolType = kProtocolTypeNvme;
    p.dataType = kNvmeDataTypeLogPage;
    p.requestValue = kNvmeLogHealthInfo;
    p.requestSubValue = 0;
    p.dataOffset = sizeof(FxProtocolData);
    p.dataLength = kNvmeLogSize;
    std::memcpy(buf, &q, sizeof q);
    std::memcpy(buf + sizeof q, &p, sizeof p);
    DWORD got = 0;
    if (!DeviceIoControl(h, kIoctlStorageQueryProperty, buf, sizeof buf, buf, sizeof buf, &got, nullptr))
        return false;
    FxProtocolDescriptor desc;
    if (got < sizeof desc)
        return false;
    std::memcpy(&desc, buf, sizeof desc);
    if (desc.version != sizeof desc || desc.size != sizeof desc)
        return false;
    const size_t start = offsetof(FxProtocolDescriptor, data) + desc.data.dataOffset;
    if (desc.data.dataLength < kNvmeLogSize || start + kNvmeLogSize > sizeof buf)
        return false;
    DiskHealthReader::parseNvmeLog(d, buf + start);
    return true;
}

QList<DiskHealthInfo> readWindows()
{
    QList<DiskHealthInfo> out;
    for (int n = 0; n < 32; ++n) {
        // No read/write access is needed for these queries, so this works without admin rights.
        HANDLE h = openDrive(n, 0);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        DiskHealthInfo d;
        d.device = QStringLiteral("PhysicalDrive%1").arg(n);

        unsigned char dbuf[1024];
        std::memset(dbuf, 0, sizeof dbuf);
        FxPropertyQuery q{kStorageDeviceProperty, kPropertyStandardQuery};
        DWORD got = 0;
        DWORD bus = 0;
        if (DeviceIoControl(h, kIoctlStorageQueryProperty, &q, sizeof q, dbuf, sizeof dbuf, &got, nullptr)
            && got >= sizeof(FxDeviceDescriptor)) {
            FxDeviceDescriptor dd;
            std::memcpy(&dd, dbuf, sizeof dd);
            const QString vendor = descriptorString(dbuf, got, dd.vendorIdOffset);
            d.model = descriptorString(dbuf, got, dd.productIdOffset);
            if (!vendor.isEmpty() && !d.model.startsWith(vendor, Qt::CaseInsensitive))
                d.model = vendor + QLatin1Char(' ') + d.model;
            d.firmware = descriptorString(dbuf, got, dd.productRevisionOffset);
            d.serial = descriptorString(dbuf, got, dd.serialNumberOffset);
            bus = dd.busType;
            d.interconnect = busName(bus);
            d.internal = !dd.removableMedia && bus != 7;
        }
        if (bus == 14 || bus == 15) {   // virtual disks (VHD, file-backed)
            CloseHandle(h);
            continue;
        }

        unsigned char gbuf[256];
        if (DeviceIoControl(h, kIoctlDiskGetDriveGeometryEx, nullptr, 0, gbuf, sizeof gbuf, &got, nullptr) && got >= 32) {
            LONGLONG size = 0;   // DISK_GEOMETRY_EX.DiskSize, right after the 24-byte DISK_GEOMETRY
            std::memcpy(&size, gbuf + 24, sizeof size);
            d.capacity = size;
        }

        bool ok = readNvmeLog(h, d);
        CloseHandle(h);
        if (!ok && bus == 17) {
            // Older Windows builds want a read-write handle (needs admin rights).
            HANDLE rw = openDrive(n, GENERIC_READ | GENERIC_WRITE);
            if (rw != INVALID_HANDLE_VALUE) {
                ok = readNvmeLog(rw, d);
                CloseHandle(rw);
            }
        }
        if (!ok) {
            if (bus == 7)
                d.note = QStringLiteral("Диск подключён по USB, а USB-переходники обычно не передают данные SMART.");
            else if (bus == 17)
                d.note = QStringLiteral("Windows не отдала журнал SMART этого диска.");
            else
                d.note = QStringLiteral("Folix читает износ только у NVMe-дисков.");
        }
        out.append(d);
    }
    return out;
}

} // namespace

#endif // Q_OS_WIN

QList<DiskHealthInfo> DiskHealthReader::readAll()
{
    QList<DiskHealthInfo> disks;
#if defined(Q_OS_MACOS)
    disks = readMac();
#elif defined(Q_OS_WIN)
    disks = readWindows();
#endif
    sortDisks(disks);
    return disks;
}
