#include "partitions.h"
#include <algorithm>
#include "bitlocker.h"

namespace {
uint32_t le32(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
uint64_t le64(const uint8_t* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

std::string utf16ToUtf8(const uint8_t* p, size_t units) {
    std::string s;
    for (size_t i = 0; i < units; i++) {
        uint32_t c = p[2 * i] | p[2 * i + 1] << 8;
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units) {
            uint32_t d = p[2 * i + 2] | p[2 * i + 3] << 8;
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
        }
        if (c < 0x20 || (c >= 0xD800 && c < 0xE000)) continue;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 63)); s += (char)(0x80 | (c & 63));
        } else {
            s += (char)(0xF0 | c >> 18); s += (char)(0x80 | (c >> 12 & 63));
            s += (char)(0x80 | (c >> 6 & 63)); s += (char)(0x80 | (c & 63));
        }
    }
    return s;
}

void add(BlockDevice& disk, std::vector<Partition>& out, uint64_t start, uint64_t size,
         std::string label) {
    if (!size || start >= disk.size() || size > disk.size() - start) return;
    Partition p;
    p.start = start;
    p.size = size;
    p.label = std::move(label);
    SliceDevice slice(disk, start, size);
    p.kind = probeVolume(slice);
    out.push_back(std::move(p));
}

bool readGpt(BlockDevice& disk, uint64_t headerLba, std::vector<Partition>& out) {
    const uint32_t ss = disk.sectorSize();
    std::vector<uint8_t> h(ss);
    if (disk.read(headerLba * ss, h.data(), ss) || memcmp(h.data(), "EFI PART", 8)) return false;
    const uint64_t table = le64(&h[72]);
    const uint32_t count = le32(&h[80]), entry = le32(&h[84]);
    if (entry < 128 || entry > 4096 || !count || count > 1024) return false;
    size_t bytes = (size_t)count * entry;
    bytes = (bytes + ss - 1) / ss * ss;
    std::vector<uint8_t> t(bytes);
    if (table > disk.size() / ss || disk.read(table * ss, t.data(), bytes)) return false;
    static const uint8_t none[16] = {};
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = &t[(size_t)i * entry];
        const uint64_t first = le64(e + 32), last = le64(e + 40);
        if (!memcmp(e, none, 16) || last < first || last >= disk.size() / ss) continue;
        add(disk, out, first * ss, (last - first + 1) * ss, utf16ToUtf8(e + 56, 36));
    }
    return true;
}
}  // namespace

// Formats that own the very first sector.
static VolumeKind probeStart(const uint8_t* b) {
    if (BitLockerVolume::probe(b)) return VolumeKind::BitLocker;
    if (!memcmp(&b[3], "NTFS    ", 8)) return VolumeKind::Ntfs;
    if (!memcmp(&b[3], "EXFAT   ", 8)) return VolumeKind::ExFat;
    if (!memcmp(&b[54], "FAT", 3) || !memcmp(&b[82], "FAT32", 5)) return VolumeKind::Fat;
    if (!memcmp(b, "LUKS\xba\xbe", 6)) return VolumeKind::Luks;
    if (!memcmp(b, "XFSB", 4)) return VolumeKind::Xfs;
    if (!memcmp(&b[32], "NXSB", 4)) return VolumeKind::Apfs;
    return VolumeKind::Unknown;
}

VolumeKind probeVolume(BlockDevice& dev) {
    std::vector<uint8_t> b(4096);
    if (dev.size() < b.size() || dev.read(0, b.data(), b.size())) return VolumeKind::Unknown;
    const VolumeKind k = probeStart(b.data());
    if (k != VolumeKind::Unknown) return k;
    if (b[1080] == 0x53 && b[1081] == 0xEF) return VolumeKind::Ext;
    if (!memcmp(&b[1024], "H+", 2) || !memcmp(&b[1024], "HX", 2)) return VolumeKind::HfsPlus;
    if (le32(&b[1024]) == 0xF2F52010) return VolumeKind::F2fs;
    if (dev.size() >= 69632 && !dev.read(65536, b.data(), b.size()) && !memcmp(&b[64], "_BHRfS_M", 8))
        return VolumeKind::Btrfs;
    return VolumeKind::Unknown;
}

int listPartitions(BlockDevice& disk, std::vector<Partition>& out) {
    out.clear();
    const uint32_t ss = disk.sectorSize();
    std::vector<uint8_t> b(ss);
    if (int r = disk.read(0, b.data(), ss)) return r;

    // Drives formatted without a partition table start directly with a volume.
    if (probeStart(b.data()) != VolumeKind::Unknown) {
        add(disk, out, 0, disk.size(), "");
        return 0;
    }
    if (b[510] == 0x55 && b[511] == 0xAA) {
        bool gpt = false;
        for (int i = 0; i < 4; i++) gpt |= b[446 + 16 * i + 4] == 0xEE;
        if (!gpt) {
            for (int i = 0; i < 4; i++) {
                const uint8_t* e = &b[446 + 16 * i];
                const uint64_t start = le32(e + 8), count = le32(e + 12);
                if (!e[4] || !count) continue;
                if (e[4] != 0x05 && e[4] != 0x0F && e[4] != 0x85) {
                    add(disk, out, start * ss, count * ss, "");
                    continue;
                }
                uint64_t ebr = start;  // extended partition: walk the linked list
                for (int guard = 0; guard < 128; guard++) {
                    std::vector<uint8_t> x(ss);
                    if (ebr >= disk.size() / ss || disk.read(ebr * ss, x.data(), ss)) break;
                    if (x[510] != 0x55 || x[511] != 0xAA) break;
                    if (x[450]) add(disk, out, (ebr + le32(&x[454])) * ss, (uint64_t)le32(&x[458]) * ss, "");
                    if (!x[466] || !le32(&x[470])) break;
                    ebr = start + le32(&x[470]);
                }
            }
            if (!out.empty()) return 0;
        }
    }
    if (!readGpt(disk, 1, out)) readGpt(disk, disk.size() / ss - 1, out);
    // Checked last: a partitioned disk can still carry the superblock of an older format.
    if (out.empty() && probeVolume(disk) != VolumeKind::Unknown) add(disk, out, 0, disk.size(), "");
    return 0;
}
