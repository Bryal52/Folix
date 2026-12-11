// FolixRecover: finds deleted files on FAT12/16/32 and exFAT volumes by reading the raw device
// (/dev/rdiskNsM) and copies them out. No Qt, so it stays tiny and can run as root.
//
// Folix runs it through `osascript ... with administrator privileges` (macOS asks for the password),
// or directly when the device node is readable (disk images attached by the user, tests).
//
//   FolixRecover scan    <device> [--out FILE] [--stop FILE]
//   FolixRecover restore <device> <spec> <outdir> [--owner UID:GID] [--out FILE] [--stop FILE]
//
// Output: one JSON object per line (to FILE when --out is given, so a root process can report to
// a file the app owns). The scan stops early when the --stop file appears.
// Spec lines for restore: cluster \t size \t chain(0|1) \t mtime (Unix time, 0 unknown) \t relative/path

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <grp.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/disk.h>
#include <sys/ioctl.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// ---------- output ----------

FILE* g_out = stdout;
std::string g_stopPath;

std::string jsonStr(const std::string& s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += char(c);
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            o += buf;
        } else {
            o += char(c);
        }
    }
    return o + "\"";
}

void emit(const std::string& line)
{
    std::fputs(line.c_str(), g_out);
    std::fputc('\n', g_out);
    std::fflush(g_out);
}

void fail(const std::string& code, const std::string& detail = {})
{
    emit("{\"type\":\"error\",\"code\":" + jsonStr(code) + ",\"detail\":" + jsonStr(detail) + "}");
}

bool stopRequested()
{
    if (g_stopPath.empty())
        return false;
    static auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    static bool stopped = false;
    const auto now = std::chrono::steady_clock::now();
    if (!stopped && now - last > std::chrono::milliseconds(150)) {
        last = now;
        stopped = ::access(g_stopPath.c_str(), F_OK) == 0;
    }
    return stopped;
}

uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32); }

void appendUtf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out += char(cp);
    } else if (cp < 0x800) {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    } else {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}

// UTF-16 to UTF-8; characters that cannot be in a file name become "_".
std::string fromUtf16(const std::vector<uint16_t>& u)
{
    std::string out;
    for (size_t i = 0; i < u.size(); ++i) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x20 || c == '/')
            c = '_';
        appendUtf8(out, c);
    }
    return out;
}

// ---------- device ----------

struct Device {
    int fd = -1;
    uint32_t block = 512;
    uint64_t size = 0;

    bool open(const std::string& path, std::string& err)
    {
        fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            err = std::strerror(errno);
            return false;
        }
        struct stat st {};
        ::fstat(fd, &st);
        if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
#ifdef __APPLE__
            uint32_t bs = 0;
            uint64_t count = 0;
            if (::ioctl(fd, DKIOCGETBLOCKSIZE, &bs) == 0 && bs >= 512)
                block = bs;
            if (::ioctl(fd, DKIOCGETBLOCKCOUNT, &count) == 0)
                size = count * block;
#endif
        } else {
            size = uint64_t(st.st_size);
        }
        return true;
    }

    // Reads any range; raw devices only take whole blocks at block offsets, so it reads around it.
    bool read(uint64_t off, void* dst, size_t len)
    {
        if (len == 0)
            return true;
        const uint64_t a = off - off % block;
        const uint64_t e = ((off + len + block - 1) / block) * block;
        uint8_t* out = static_cast<uint8_t*>(dst);
        std::vector<uint8_t> tmp;
        uint8_t* buf = out;
        if (a != off || e != off + len) {
            tmp.resize(size_t(e - a));
            buf = tmp.data();
        }
        size_t done = 0;
        const size_t want = size_t(e - a);
        while (done < want) {
            const size_t chunk = std::min<size_t>(want - done, 8u << 20);
            const ssize_t n = ::pread(fd, buf + done, chunk, off_t(a + done));
            if (n <= 0)
                break;
            done += size_t(n);
        }
        if (done < want)
            std::memset(buf + done, 0, want - done);
        if (buf != out)
            std::memcpy(out, buf + (off - a), len);
        return done >= std::min<uint64_t>(want, (off - a) + len);
    }
};

// ---------- what was found ----------

struct Found {
    std::string dir;   // "/" or "/Photos/2024"
    std::string name;
    uint64_t size = 0;
    uint32_t cluster = 0;
    bool chain = false;   // exFAT: the FAT chain is still there and is followed
    int64_t mtime = 0;    // Unix time, 0 if unknown
    int quality = 0;      // 0 good, 1 partly overwritten, 2 overwritten
    bool inDeletedDir = false;
};

// FAT keeps local time; exFAT may add its offset from UTC (in 15-minute steps).
int64_t fatTime(uint16_t date, uint16_t time, bool hasOffset = false, int offsetQuarters = 0)
{
    if (date == 0)
        return 0;
    struct tm tm {};
    tm.tm_mday = date & 31;
    tm.tm_mon = ((date >> 5) & 15) - 1;
    tm.tm_year = 80 + (date >> 9);
    tm.tm_sec = (time & 31) * 2;
    tm.tm_min = (time >> 5) & 63;
    tm.tm_hour = time >> 11;
    if (tm.tm_mday < 1 || tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 59)
        return 0;
    if (hasOffset)
        return int64_t(timegm(&tm)) - int64_t(offsetQuarters) * 15 * 60;
    tm.tm_isdst = -1;
    return int64_t(std::mktime(&tm));
}

// ---------- file systems ----------

class Volume {
public:
    virtual ~Volume() = default;
    virtual std::string fsName() const = 0;
    virtual std::string label() const { return m_label; }
    uint32_t clusterSize() const { return m_cs; }
    uint32_t clusterCount() const { return m_count; }
    uint64_t clusterOffset(uint32_t c) const { return m_heap + uint64_t(c - 2) * m_cs; }
    bool validCluster(uint32_t c) const { return c >= 2 && c < m_count + 2; }

    virtual void prepare() {}   // reads what the info line needs
    virtual void scan() = 0;
    virtual bool inUse(uint32_t c) = 0;
    // The clusters of a deleted file: from the FAT chain when it is still whole, else in a row.
    virtual std::vector<uint32_t> fileClusters(uint32_t first, uint64_t size, bool chain) = 0;

    std::vector<Found> found;
    uint64_t dirsSeen = 0;

protected:
    Device* m_dev = nullptr;
    uint64_t m_heap = 0;   // byte offset of cluster 2
    uint32_t m_cs = 0;
    uint32_t m_count = 0;
    std::string m_label;
    std::unordered_set<uint32_t> m_visited;   // directory clusters already read

    std::vector<uint32_t> contiguous(uint32_t first, uint64_t size) const
    {
        std::vector<uint32_t> out;
        const uint64_t n = (size + m_cs - 1) / m_cs;
        for (uint64_t i = 0; i < n; ++i)
            out.push_back(uint32_t(first + i));
        return out;
    }

    int quality(const std::vector<uint32_t>& clusters)
    {
        size_t used = 0;
        for (uint32_t c : clusters) {
            if (!validCluster(c) || inUse(c))
                ++used;
        }
        if (used == 0)
            return 0;
        return used == clusters.size() ? 2 : 1;
    }

    void report(Found f)
    {
        if (f.size == 0)
            f.quality = 0;
        found.push_back(f);
        const size_t id = found.size() - 1;
        emit("{\"type\":\"file\",\"id\":" + std::to_string(id) + ",\"dir\":" + jsonStr(f.dir) + ",\"name\":" + jsonStr(f.name)
             + ",\"size\":" + std::to_string(f.size) + ",\"cluster\":" + std::to_string(f.cluster)
             + ",\"chain\":" + (f.chain ? "true" : "false") + ",\"mtime\":" + std::to_string(f.mtime)
             + ",\"quality\":" + std::to_string(f.quality) + ",\"inDeletedDir\":" + (f.inDeletedDir ? "true" : "false") + "}");
    }

    void progress(bool force = false)
    {
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - last < std::chrono::milliseconds(200))
            return;
        last = now;
        emit("{\"type\":\"progress\",\"dirs\":" + std::to_string(dirsSeen) + ",\"found\":" + std::to_string(found.size()) + "}");
    }

    std::vector<uint8_t> readClusters(const std::vector<uint32_t>& clusters)
    {
        std::vector<uint8_t> buf(clusters.size() * size_t(m_cs));
        size_t i = 0;
        while (i < clusters.size()) {
            size_t j = i + 1;   // read runs of neighbours at once
            while (j < clusters.size() && clusters[j] == clusters[j - 1] + 1 && j - i < 256)
                ++j;
            m_dev->read(clusterOffset(clusters[i]), buf.data() + i * m_cs, (j - i) * size_t(m_cs));
            i = j;
        }
        return buf;
    }

    static std::string join(const std::string& dir, const std::string& name)
    {
        return dir == "/" ? "/" + name : dir + "/" + name;
    }
};

// FAT entries are read on demand, a chunk at a time (a big FAT32 disk has a FAT of many megabytes).
class FatTable {
public:
    // bits: 12, 16 or 32; mask: 0x0FFFFFFF for FAT32, all 32 bits for exFAT.
    void init(Device* dev, uint64_t offset, uint64_t bytes, int bits, uint32_t mask = 0xFFFFFFFF)
    {
        m_dev = dev;
        m_off = offset;
        m_bytes = bytes;
        m_bits = bits;
        m_mask = mask;
    }
    uint32_t get(uint32_t c)
    {
        uint64_t pos;
        if (m_bits == 12)
            pos = c + c / 2;
        else
            pos = uint64_t(c) * (m_bits / 8);
        uint8_t b[4] = {0, 0, 0, 0};
        for (int i = 0; i < (m_bits == 12 ? 2 : m_bits / 8); ++i)
            b[i] = byteAt(pos + i);
        if (m_bits == 12) {
            const uint16_t v = le16(b);
            return (c & 1) ? (v >> 4) : (v & 0xFFF);
        }
        if (m_bits == 16)
            return le16(b);
        return le32(b) & m_mask;
    }

private:
    static constexpr uint64_t kChunk = 64 * 1024;
    uint8_t byteAt(uint64_t pos)
    {
        if (pos >= m_bytes)
            return 0;
        const uint64_t idx = pos / kChunk;
        auto it = m_cache.find(idx);
        if (it == m_cache.end()) {
            std::vector<uint8_t> chunk(kChunk);
            m_dev->read(m_off + idx * kChunk, chunk.data(), size_t(std::min<uint64_t>(kChunk, m_bytes - idx * kChunk)));
            it = m_cache.emplace(idx, std::move(chunk)).first;
        }
        return it->second[pos % kChunk];
    }
    Device* m_dev = nullptr;
    uint64_t m_off = 0, m_bytes = 0;
    int m_bits = 32;
    uint32_t m_mask = 0xFFFFFFFF;
    std::unordered_map<uint64_t, std::vector<uint8_t>> m_cache;
};

// ----- FAT12 / FAT16 / FAT32 -----

class FatVolume : public Volume {
public:
    static FatVolume* probe(Device* dev, const uint8_t* bs)
    {
        if (bs[510] != 0x55 || bs[511] != 0xAA)
            return nullptr;
        const uint32_t bps = le16(bs + 11), spc = bs[13], rsvd = le16(bs + 14), nfats = bs[16], rootEnt = le16(bs + 17);
        if ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) || spc == 0 || (spc & (spc - 1)) || rsvd == 0
            || nfats == 0 || nfats > 4)
            return nullptr;
        const uint32_t fatSz = le16(bs + 22) ? le16(bs + 22) : le32(bs + 36);
        const uint32_t totSec = le16(bs + 19) ? le16(bs + 19) : le32(bs + 32);
        if (fatSz == 0 || totSec == 0)
            return nullptr;
        const uint32_t rootSecs = (rootEnt * 32 + bps - 1) / bps;
        const uint64_t firstData = uint64_t(rsvd) + uint64_t(nfats) * fatSz + rootSecs;
        if (firstData >= totSec)
            return nullptr;
        const uint32_t count = uint32_t((totSec - firstData) / spc);

        auto* v = new FatVolume;
        v->m_dev = dev;
        v->m_bits = count < 4085 ? 12 : count < 65525 ? 16 : 32;
        v->m_cs = bps * spc;
        v->m_count = count;
        v->m_heap = firstData * bps;
        v->m_rootOff = (uint64_t(rsvd) + uint64_t(nfats) * fatSz) * bps;
        v->m_rootBytes = uint64_t(rootEnt) * 32;
        v->m_rootCluster = v->m_bits == 32 ? le32(bs + 44) : 0;
        v->m_fat.init(dev, uint64_t(rsvd) * bps, uint64_t(fatSz) * bps, v->m_bits, 0x0FFFFFFF);
        const uint8_t* lab = bs + (v->m_bits == 32 ? 71 : 43);
        std::string l(reinterpret_cast<const char*>(lab), 11);
        while (!l.empty() && l.back() == ' ')
            l.pop_back();
        v->m_label = l == "NO NAME" ? std::string() : l;
        return v;
    }

    std::string fsName() const override { return "FAT" + std::to_string(m_bits); }

    bool inUse(uint32_t c) override { return m_fat.get(c) != 0; }

    std::vector<uint32_t> fileClusters(uint32_t first, uint64_t size, bool) override
    {
        return contiguous(first, size);   // a deleted file's chain is zeroed: assume it lay in a row
    }

    void scan() override
    {
        std::vector<uint8_t> root;
        if (m_bits == 32) {
            root = readClusters(chainOf(m_rootCluster));
            m_visited.insert(m_rootCluster);
        } else {
            root.resize(size_t(m_rootBytes));
            m_dev->read(m_rootOff, root.data(), root.size());
        }
        walk(root, "/", false, 0);
        progress(true);
    }

private:
    int m_bits = 32;
    uint64_t m_rootOff = 0, m_rootBytes = 0;
    uint32_t m_rootCluster = 0;
    FatTable m_fat;

    bool eoc(uint32_t v) const
    {
        return m_bits == 12 ? v >= 0xFF8 : m_bits == 16 ? v >= 0xFFF8 : v >= 0x0FFFFFF8;
    }

    std::vector<uint32_t> chainOf(uint32_t c)
    {
        std::vector<uint32_t> out;
        std::unordered_set<uint32_t> seen;
        while (validCluster(c) && seen.insert(c).second && out.size() < 1000000) {
            out.push_back(c);
            const uint32_t next = m_fat.get(c);
            if (eoc(next) || next < 2)
                break;
            c = next;
        }
        return out;
    }

    static uint8_t lfnChecksum(const uint8_t* name)
    {
        uint8_t sum = 0;
        for (int i = 0; i < 11; ++i)
            sum = uint8_t(((sum & 1) ? 0x80 : 0) + (sum >> 1) + name[i]);
        return sum;
    }

    static std::string shortName(const uint8_t* e, bool deleted)
    {
        auto part = [](const uint8_t* p, int n, bool lower) {
            std::string s;
            for (int i = 0; i < n; ++i) {
                uint8_t c = p[i];
                if (c >= 0x80 || c < 0x20 || c == '/')
                    c = '_';
                else if (lower && c >= 'A' && c <= 'Z')
                    c = uint8_t(c + 32);
                s += char(c);
            }
            while (!s.empty() && s.back() == ' ')
                s.pop_back();
            return s;
        };
        std::string base = part(e, 8, e[12] & 0x08);
        const std::string ext = part(e + 8, 3, e[12] & 0x10);
        if (!base.empty()) {
            if (deleted)
                base[0] = '_';   // the first letter is gone: the system wrote 0xE5 over it
            else if (e[0] == 0x05)
                base[0] = '_';   // a name starting with byte 0xE5 (not a letter we can show)
        }
        return ext.empty() ? base : base + "." + ext;
    }

    // The long name from the LFN entries just before an 8.3 entry, if they belong to it.
    static bool longName(const std::vector<const uint8_t*>& run, const uint8_t* e, bool deleted, std::string& out)
    {
        if (run.empty() || run.size() > 20)
            return false;
        const uint8_t sum = run.back()[13];
        for (const uint8_t* l : run) {
            if (l[13] != sum)
                return false;
        }
        uint8_t name[11];
        std::memcpy(name, e, 11);
        if (!deleted) {
            if (lfnChecksum(name) != sum)
                return false;
        }
        std::vector<uint16_t> u;
        bool end = false;
        for (auto it = run.rbegin(); it != run.rend() && !end; ++it) {   // stored last part first
            const uint8_t* l = *it;
            static const int offs[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (int o : offs) {
                const uint16_t ch = le16(l + o);
                if (ch == 0x0000) {
                    end = true;
                    break;
                }
                if (ch != 0xFFFF)
                    u.push_back(ch);
            }
        }
        if (u.empty())
            return false;
        if (deleted) {
            // The first byte of the 8.3 name is lost; the name is ours if some first byte gives the checksum,
            // most likely the long name's first letter in upper case.
            bool ok = false;
            const uint16_t f = u[0];
            if (f < 0x80) {
                name[0] = uint8_t(f >= 'a' && f <= 'z' ? f - 32 : f);
                ok = lfnChecksum(name) == sum;
            }
            for (int c = 0x20; !ok && c < 0x100; ++c) {
                name[0] = uint8_t(c);
                ok = lfnChecksum(name) == sum;
            }
            if (!ok)
                return false;
        }
        out = fromUtf16(u);
        return out != "." && out != "..";
    }

    // Does a cluster look like part of a FAT directory?
    static bool looksLikeDir(const uint8_t* p, size_t bytes)
    {
        size_t entries = 0;
        for (size_t i = 0; i + 32 <= bytes; i += 32) {
            const uint8_t* e = p + i;
            if (e[0] == 0x00)
                return true;   // the end of the folder
            const uint8_t attr = e[11];
            if ((attr & 0x3F) == 0x0F) {
                ++entries;
                continue;
            }
            if (attr & 0xC0)
                return false;
            if (e[0] != 0xE5 && e[0] != 0x05 && e[0] < 0x20)
                return false;
            for (int k = 1; k < 11; ++k) {
                if (e[k] < 0x20 && e[k] != 0x05)
                    return false;
            }
            ++entries;
        }
        return entries > 0;
    }

    static bool hasEnd(const uint8_t* p, size_t bytes)
    {
        for (size_t i = 0; i + 32 <= bytes; i += 32) {
            if (p[i] == 0x00)
                return true;
        }
        return false;
    }

    // A deleted folder: its chain is gone, so read clusters in a row while they still look like a directory.
    bool readDeletedDir(uint32_t first, std::vector<uint8_t>& out)
    {
        if (!validCluster(first) || m_visited.count(first))
            return false;
        std::vector<uint8_t> c(m_cs);
        m_dev->read(clusterOffset(first), c.data(), m_cs);
        // A folder starts with "." and ".." (and "." points to itself).
        if (std::memcmp(c.data(), ".          ", 11) != 0 || !(c[11] & 0x10)
            || std::memcmp(c.data() + 32, "..         ", 11) != 0 || !(c[32 + 11] & 0x10))
            return false;
        const uint32_t self = (uint32_t(le16(c.data() + 20)) << 16) | le16(c.data() + 26);
        if ((m_bits == 32 ? self : (self & 0xFFFF)) != (m_bits == 32 ? first : (first & 0xFFFF)))
            return false;
        m_visited.insert(first);
        out = c;
        uint32_t next = first + 1;
        while (!hasEnd(c.data(), m_cs) && validCluster(next) && !m_visited.count(next) && out.size() < (64u << 20)) {
            m_dev->read(clusterOffset(next), c.data(), m_cs);
            if (!looksLikeDir(c.data(), m_cs))
                break;
            m_visited.insert(next);
            out.insert(out.end(), c.begin(), c.end());
            ++next;
        }
        return true;
    }

    struct Item {
        std::string name;
        bool lostFirst = false;   // a deleted 8.3 name: its first letter is unknown
        bool deleted = false;
        bool isDir = false;
        uint32_t cluster = 0;
        uint64_t size = 0;
        int64_t mtime = 0;
    };

    static char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }

    // macOS keeps "._name" next to each file on FAT, with a long name; when both are deleted
    // it gives back the first letter of a short name: "_.bin" + "._a.bin" -> "a.bin".
    static void repairNames(std::vector<Item>& items)
    {
        for (Item& it : items) {
            if (!it.lostFirst || it.name.size() < 2)
                continue;
            for (const Item& o : items) {
                if (o.name.size() != it.name.size() + 2 || o.name.compare(0, 2, "._") != 0)
                    continue;
                bool same = true;
                for (size_t k = 1; k < it.name.size() && same; ++k)
                    same = lower(o.name[k + 2]) == lower(it.name[k]);
                if (same) {
                    it.name = o.name.substr(2);
                    it.lostFirst = false;
                    break;
                }
            }
        }
    }

    void walk(const std::vector<uint8_t>& buf, const std::string& path, bool deletedDir, int depth)
    {
        if (depth > 64 || stopRequested())
            return;
        ++dirsSeen;
        progress();
        std::vector<Item> items;
        std::vector<const uint8_t*> run;
        for (size_t i = 0; i + 32 <= buf.size(); i += 32) {
            const uint8_t* e = buf.data() + i;
            if (e[0] == 0x00)
                break;
            const uint8_t attr = e[11];
            if ((attr & 0x3F) == 0x0F) {
                run.push_back(e);
                continue;
            }
            std::vector<const uint8_t*> lfn;
            lfn.swap(run);
            if ((attr & 0x08) || (attr & 0xC0))
                continue;   // volume label or garbage
            if (e[0] == '.')
                continue;   // "." and ".."
            Item it;
            it.deleted = e[0] == 0xE5;
            // Only LFN entries deleted the same way can belong to a deleted 8.3 entry.
            if (it.deleted) {
                for (const uint8_t* l : lfn) {
                    if (l[0] != 0xE5) {
                        lfn.clear();
                        break;
                    }
                }
            }
            if (!longName(lfn, e, it.deleted, it.name)) {
                it.name = shortName(e, it.deleted);
                it.lostFirst = it.deleted;
            }
            if (it.name.empty())
                continue;
            it.cluster = le16(e + 26);
            if (m_bits == 32)
                it.cluster |= uint32_t(le16(e + 20)) << 16;
            it.isDir = attr & 0x10;
            it.size = it.isDir ? 0 : le32(e + 28);
            it.mtime = fatTime(le16(e + 24), le16(e + 22));
            items.push_back(it);
        }
        repairNames(items);

        for (const Item& it : items) {
            if (stopRequested())
                return;
            if (!it.deleted && !deletedDir) {
                if (it.isDir && validCluster(it.cluster) && !m_visited.count(it.cluster)) {
                    m_visited.insert(it.cluster);
                    walk(readClusters(chainOf(it.cluster)), join(path, it.name), false, depth + 1);
                }
                continue;
            }
            if (it.isDir) {
                std::vector<uint8_t> sub;
                if (readDeletedDir(it.cluster, sub))
                    walk(sub, join(path, it.name), true, depth + 1);
                continue;
            }
            if (it.size && !validCluster(it.cluster))
                continue;   // nothing to point at
            Found f;
            f.dir = path;
            f.name = it.name;
            f.size = it.size;
            f.cluster = it.size ? it.cluster : 0;
            f.mtime = it.mtime;
            f.inDeletedDir = deletedDir;
            f.quality = it.size ? quality(contiguous(it.cluster, it.size)) : 0;
            report(f);
        }
    }
};

// ----- exFAT -----

class ExFatVolume : public Volume {
public:
    static ExFatVolume* probe(Device* dev, const uint8_t* bs)
    {
        if (std::memcmp(bs + 3, "EXFAT   ", 8) != 0)
            return nullptr;
        const uint32_t bpsShift = bs[108], spcShift = bs[109];
        if (bpsShift < 9 || bpsShift > 12 || spcShift > 25 - bpsShift)
            return nullptr;
        auto* v = new ExFatVolume;
        v->m_dev = dev;
        const uint64_t bps = 1ull << bpsShift;
        v->m_cs = uint32_t(bps << spcShift);
        v->m_count = le32(bs + 92);
        v->m_heap = uint64_t(le32(bs + 88)) * bps;
        v->m_root = le32(bs + 96);
        v->m_fat.init(dev, uint64_t(le32(bs + 80)) * bps, uint64_t(le32(bs + 84)) * bps, 32);
        return v;
    }

    std::string fsName() const override { return "exFAT"; }

    bool inUse(uint32_t c) override
    {
        if (!validCluster(c))
            return true;
        const uint32_t i = c - 2;
        if (i / 8 >= m_bitmap.size())
            return false;
        return m_bitmap[i / 8] & (1u << (i % 8));
    }

    std::vector<uint32_t> fileClusters(uint32_t first, uint64_t size, bool chain) override
    {
        if (chain) {
            std::vector<uint32_t> c;
            if (followChain(first, size, c))
                return c;
        }
        return contiguous(first, size);
    }

    void prepare() override
    {
        std::vector<uint32_t> rootClusters;
        followChain(m_root, 0, rootClusters);
        m_rootBuf = readClusters(rootClusters);
        for (uint32_t c : rootClusters)
            m_visited.insert(c);
        const std::vector<uint8_t>& root = m_rootBuf;
        // Allocation bitmap and volume label from the root.
        for (size_t i = 0; i + 32 <= root.size(); i += 32) {
            const uint8_t* e = root.data() + i;
            if (e[0] == 0x00)
                break;
            if (e[0] == 0x81 && m_bitmap.empty()) {
                const uint32_t first = le32(e + 20);
                const uint64_t len = le64(e + 24);
                if (validCluster(first) && len < (1ull << 31)) {
                    m_bitmap.resize(size_t(len));
                    m_dev->read(clusterOffset(first), m_bitmap.data(), m_bitmap.size());
                }
            } else if (e[0] == 0x83) {
                std::vector<uint16_t> u;
                for (int k = 0; k < std::min<int>(e[1], 11); ++k)
                    u.push_back(le16(e + 2 + k * 2));
                m_label = fromUtf16(u);
            }
        }
    }

    void scan() override
    {
        walk(m_rootBuf, "/", false, 0);
        progress(true);
    }

private:
    uint32_t m_root = 0;
    std::vector<uint8_t> m_rootBuf;
    std::vector<uint8_t> m_bitmap;
    FatTable m_fat;

    // Follows the FAT; with size > 0 the chain must be exactly as long as the data.
    bool followChain(uint32_t c, uint64_t size, std::vector<uint32_t>& out)
    {
        out.clear();
        const uint64_t need = size ? (size + m_cs - 1) / m_cs : 0;
        std::unordered_set<uint32_t> seen;
        while (validCluster(c) && seen.insert(c).second && out.size() < 4000000) {
            out.push_back(c);
            if (need && out.size() == need)
                return m_fat.get(c) == 0xFFFFFFFF;
            const uint32_t next = m_fat.get(c);
            if (next == 0xFFFFFFFF)
                return need == 0;
            c = next;
        }
        return need == 0 && !out.empty();
    }

    std::vector<uint32_t> dirClusters(uint32_t first, uint64_t len, bool noChain)
    {
        if (noChain)
            return contiguous(first, len);
        std::vector<uint32_t> c;
        if (followChain(first, len, c))
            return c;
        return contiguous(first, len);
    }

    static bool plausibleDir(const std::vector<uint8_t>& buf)
    {
        // The first entry of a folder that held files is a File entry (in use or deleted).
        return buf.size() >= 32 && (buf[0] == 0x85 || buf[0] == 0x05 || buf[0] == 0x00);
    }

    static int64_t exTime(uint32_t t, uint8_t utcOffset)
    {
        if (t == 0)
            return 0;
        int quarters = utcOffset & 0x7F;
        if (quarters >= 64)
            quarters -= 128;
        return fatTime(uint16_t(t >> 16), uint16_t(t & 0xFFFF), utcOffset & 0x80, quarters);
    }

    void walk(const std::vector<uint8_t>& buf, const std::string& path, bool deletedDir, int depth)
    {
        if (depth > 64 || stopRequested())
            return;
        ++dirsSeen;
        progress();
        const size_t n = buf.size() / 32;
        size_t i = 0;
        while (i < n) {
            const uint8_t* e = buf.data() + i * 32;
            const uint8_t t = e[0];
            if (t == 0x00)
                break;
            if (t != 0x85 && t != 0x05) {
                ++i;
                continue;
            }
            const bool deleted = t == 0x05;
            const uint32_t sec = e[1];
            if (sec < 2 || sec > 18 || i + sec >= n) {
                ++i;
                continue;
            }
            const uint8_t* s = e + 32;
            const uint8_t streamType = deleted ? 0x40 : 0xC0, nameType = deleted ? 0x41 : 0xC1;
            if (s[0] != streamType) {
                ++i;
                continue;
            }
            const uint32_t nameLen = s[3];
            std::vector<uint16_t> u;
            bool ok = nameLen > 0;
            for (uint32_t k = 2; k <= sec && ok; ++k) {
                const uint8_t* ne = e + k * 32;
                if (ne[0] != nameType) {
                    if ((ne[0] & 0x80) == (deleted ? 0 : 0x80) && (ne[0] & 0x40))
                        continue;   // another secondary entry of the same set
                    ok = false;
                    break;
                }
                for (int c = 0; c < 15 && u.size() < nameLen; ++c)
                    u.push_back(le16(ne + 2 + c * 2));
            }
            if (!ok || u.size() != nameLen) {
                ++i;
                continue;
            }
            const std::string name = fromUtf16(u);
            const bool isDir = le16(e + 4) & 0x10;
            const bool noChain = s[1] & 0x02;
            const uint32_t first = le32(s + 20);
            const uint64_t len = le64(s + 24);
            i += sec + 1;
            if (name == "." || name == "..")
                continue;

            if (!deleted && !deletedDir) {
                if (isDir && validCluster(first) && !m_visited.count(first)) {
                    const auto clusters = dirClusters(first, len, noChain);
                    for (uint32_t c : clusters)
                        m_visited.insert(c);
                    walk(readClusters(clusters), join(path, name), false, depth + 1);
                }
                continue;
            }
            if (isDir) {
                if (!validCluster(first) || m_visited.count(first) || len == 0 || len > (64u << 20))
                    continue;
                const auto clusters = dirClusters(first, len, noChain);
                const auto sub = readClusters(clusters);
                if (!plausibleDir(sub))
                    continue;
                for (uint32_t c : clusters)
                    m_visited.insert(c);
                walk(sub, join(path, name), true, depth + 1);
                continue;
            }
            Found f;
            f.dir = path;
            f.name = name;
            f.size = len;
            f.mtime = exTime(le32(e + 12), e[23]);
            f.inDeletedDir = deletedDir;
            if (len) {
                if (!validCluster(first))
                    continue;
                f.cluster = first;
                std::vector<uint32_t> chain;
                f.chain = !noChain && followChain(first, len, chain);
                f.quality = quality(f.chain ? chain : contiguous(first, len));
            }
            report(f);
        }
    }
};

Volume* openVolume(Device& dev)
{
    std::vector<uint8_t> bs(512);
    if (!dev.read(0, bs.data(), bs.size()))
        return nullptr;
    if (Volume* v = ExFatVolume::probe(&dev, bs.data()))
        return v;
    if (std::memcmp(bs.data() + 3, "NTFS", 4) == 0)
        return nullptr;
    return FatVolume::probe(&dev, bs.data());
}

// "/dev/rdisk4s1" -> "disk4"
std::string wholeDisk(const std::string& dev)
{
    std::string b = dev.substr(dev.rfind('/') + 1);
    if (b.rfind("rdisk", 0) == 0)
        b = b.substr(1);
    if (b.rfind("disk", 0) != 0)
        return {};
    size_t k = 4;
    while (k < b.size() && b[k] >= '0' && b[k] <= '9')
        ++k;
    return b.substr(0, k);
}


uid_t g_uid = uid_t(-1);
gid_t g_gid = gid_t(-1);

void giveToUser(int fd)
{
    if (g_uid != uid_t(-1))
        (void)::fchown(fd, g_uid, g_gid);
}

// Creates the folders of the original path under the output folder.
bool makeDirs(const std::string& outdir, const std::vector<std::string>& parts, std::string& dir)
{
    dir = outdir;
    for (const std::string& p : parts) {
        dir += "/" + p;
        struct stat st {};
        if (::lstat(dir.c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode))
                return false;
            continue;
        }
        if (::mkdir(dir.c_str(), 0755) != 0)
            return false;
        if (g_uid != uid_t(-1))
            (void)::lchown(dir.c_str(), g_uid, g_gid);
    }
    return true;
}

// "photo.jpg" -> "photo (2).jpg" until the name is free.
int createUnique(const std::string& dir, const std::string& name, std::string& path)
{
    const size_t dot = name.rfind('.');
    const std::string base = dot != std::string::npos && dot > 0 ? name.substr(0, dot) : name;
    const std::string ext = dot != std::string::npos && dot > 0 ? name.substr(dot) : std::string();
    for (int n = 1; n < 10000; ++n) {
        path = dir + "/" + (n == 1 ? name : base + " (" + std::to_string(n) + ")" + ext);
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    return -1;
}

struct SpecLine {
    uint32_t cluster = 0;
    uint64_t size = 0;
    bool chain = false;
    int64_t mtime = 0;
    std::vector<std::string> parts;
};

std::vector<SpecLine> readSpec(const std::string& path)
{
    std::vector<SpecLine> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        size_t pos = 0;
        for (int k = 0; k < 4; ++k) {
            const size_t tab = line.find('\t', pos);
            if (tab == std::string::npos)
                break;
            f.push_back(line.substr(pos, tab - pos));
            pos = tab + 1;
        }
        if (f.size() != 4)
            continue;
        SpecLine s;
        s.cluster = uint32_t(std::strtoul(f[0].c_str(), nullptr, 10));
        s.size = std::strtoull(f[1].c_str(), nullptr, 10);
        s.chain = f[2] == "1";
        s.mtime = std::strtoll(f[3].c_str(), nullptr, 10);
        const std::string rel = line.substr(pos);
        size_t a = 0;
        while (a <= rel.size()) {
            size_t b = rel.find('/', a);
            if (b == std::string::npos)
                b = rel.size();
            const std::string part = rel.substr(a, b - a);
            if (!part.empty() && part != "." && part != "..")
                s.parts.push_back(part);
            a = b + 1;
        }
        if (!s.parts.empty())
            out.push_back(s);
    }
    return out;
}

int restore(Device& dev, Volume& vol, const std::string& device, const std::string& specPath, const std::string& outdir)
{
    struct stat ost {};
    struct statfs sf {};
    if (::stat(outdir.c_str(), &ost) != 0 || !S_ISDIR(ost.st_mode) || ::statfs(outdir.c_str(), &sf) != 0) {
        fail("outdir", std::strerror(errno));
        return 1;
    }
    // Writing to the disk being recovered could overwrite the very data we are reading.
    const std::string target = wholeDisk(sf.f_mntfromname);
    if (target.empty() || target == wholeDisk(device)) {
        fail("samedisk", sf.f_mntfromname);
        return 1;
    }
    const std::vector<SpecLine> spec = readSpec(specPath);
    uint64_t total = 0, done = 0;
    for (const SpecLine& s : spec)
        total += s.size;
    int restored = 0, failed = 0;
    auto last = std::chrono::steady_clock::now();
    const uint32_t cs = vol.clusterSize();
    std::vector<uint8_t> buf;
    for (const SpecLine& s : spec) {
        if (stopRequested())
            break;
        std::vector<std::string> dirs(s.parts.begin(), s.parts.end() - 1);
        std::string dir, path;
        if (!makeDirs(outdir, dirs, dir)) {
            ++failed;
            emit("{\"type\":\"failed\",\"name\":" + jsonStr(s.parts.back()) + ",\"detail\":" + jsonStr(std::strerror(errno)) + "}");
            continue;
        }
        const int fd = createUnique(dir, s.parts.back(), path);
        if (fd < 0) {
            ++failed;
            emit("{\"type\":\"failed\",\"name\":" + jsonStr(s.parts.back()) + ",\"detail\":" + jsonStr(std::strerror(errno)) + "}");
            continue;
        }
        bool ok = true;
        uint64_t left = s.size;
        if (left) {
            const std::vector<uint32_t> clusters = vol.fileClusters(s.cluster, s.size, s.chain);
            size_t i = 0;
            while (i < clusters.size() && left && ok) {
                size_t j = i + 1;
                while (j < clusters.size() && clusters[j] == clusters[j - 1] + 1 && j - i < 128)
                    ++j;
                const size_t bytes = size_t(std::min<uint64_t>(left, uint64_t(j - i) * cs));
                buf.resize(size_t(j - i) * cs);
                if (!vol.validCluster(clusters[i]) || !vol.validCluster(clusters[j - 1]))
                    std::memset(buf.data(), 0, buf.size());
                else
                    dev.read(vol.clusterOffset(clusters[i]), buf.data(), buf.size());
                if (::write(fd, buf.data(), bytes) != ssize_t(bytes))
                    ok = false;
                left -= bytes;
                done += bytes;
                i = j;
                const auto now = std::chrono::steady_clock::now();
                if (now - last > std::chrono::milliseconds(200)) {
                    last = now;
                    emit("{\"type\":\"progress\",\"bytes\":" + std::to_string(done) + ",\"total\":" + std::to_string(total) + "}");
                }
                if (stopRequested())
                    break;
            }
        }
        giveToUser(fd);
        const time_t t = time_t(s.mtime);
        if (t > 0) {
            struct timeval tv[2] = {{t, 0}, {t, 0}};
            (void)::futimes(fd, tv);
        }
        ::close(fd);
        if (!ok) {
            ++failed;
            emit("{\"type\":\"failed\",\"name\":" + jsonStr(s.parts.back()) + ",\"detail\":" + jsonStr(std::strerror(errno)) + "}");
            continue;
        }
        ++restored;
        emit("{\"type\":\"restored\",\"path\":" + jsonStr(path) + ",\"size\":" + std::to_string(s.size) + "}");
    }
    emit("{\"type\":\"done\",\"restored\":" + std::to_string(restored) + ",\"failed\":" + std::to_string(failed)
         + ",\"stopped\":" + (stopRequested() ? "true" : "false") + "}");
    return 0;
}

int usage()
{
    std::fprintf(stderr,
                 "usage: FolixRecover scan <device> [--out FILE] [--stop FILE]\n"
                 "       FolixRecover restore <device> <spec> <outdir> [--owner UID:GID] [--out FILE] [--stop FILE]\n");
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    std::vector<std::string> pos;
    std::string outPath;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) {
            outPath = argv[++i];
        } else if (a == "--stop" && i + 1 < argc) {
            g_stopPath = argv[++i];
        } else if (a == "--owner" && i + 1 < argc) {
            unsigned long u = 0, g = 0;
            if (std::sscanf(argv[++i], "%lu:%lu", &u, &g) == 2) {
                g_uid = uid_t(u);
                g_gid = gid_t(g);
            }
        } else {
            pos.push_back(a);
        }
    }
    if (!outPath.empty()) {
        // The app creates the file; it is only written here (never created, never through a link).
        const int fd = ::open(outPath.c_str(), O_WRONLY | O_TRUNC | O_NOFOLLOW);
        FILE* f = fd >= 0 ? ::fdopen(fd, "w") : nullptr;
        if (!f) {
            std::fprintf(stderr, "cannot write %s\n", outPath.c_str());
            return 1;
        }
        g_out = f;
    }
    if (pos.size() < 2)
        return usage();
    const std::string cmd = pos[0], device = pos[1];
    if (!(cmd == "scan" && pos.size() == 2) && !(cmd == "restore" && pos.size() == 4))
        return usage();

    Device dev;
    std::string err;
    if (!dev.open(device, err)) {
        fail(errno == EACCES || errno == EPERM ? "perm" : "open", err);
        return 1;
    }
    // Only opening the raw disk needs root. Everything else (parsing what is on the disk,
    // creating folders and files) runs as the user, so a crafted disk or a swapped folder
    // can't make root write anywhere.
    if (::geteuid() == 0) {
        if (g_uid == uid_t(-1) || g_uid == 0) {
            fail("owner");
            return 1;
        }
        if (::setgroups(1, &g_gid) != 0 || ::setgid(g_gid) != 0 || ::setuid(g_uid) != 0 || ::setuid(0) == 0) {
            fail("privileges", std::strerror(errno));
            return 1;
        }
    }
    Volume* vol = openVolume(dev);
    if (!vol) {
        fail("fs");
        return 1;
    }
    vol->prepare();
    emit("{\"type\":\"info\",\"fs\":" + jsonStr(vol->fsName()) + ",\"label\":" + jsonStr(vol->label())
         + ",\"clusterSize\":" + std::to_string(vol->clusterSize()) + ",\"clusters\":" + std::to_string(vol->clusterCount())
         + ",\"bytes\":" + std::to_string(dev.size) + "}");

    int rc = 0;
    if (cmd == "scan") {
        vol->scan();
        emit("{\"type\":\"done\",\"files\":" + std::to_string(vol->found.size()) + ",\"dirs\":" + std::to_string(vol->dirsSeen)
             + ",\"stopped\":" + (stopRequested() ? "true" : "false") + "}");
    } else {
        rc = restore(dev, *vol, device, pos[2], pos[3]);
    }
    delete vol;
    ::close(dev.fd);
    return rc;
}
