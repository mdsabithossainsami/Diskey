// Drives ScsiDisk against a simulated USB drive that stalls, fails and disconnects.
#include <random>
#include "fake_drive.h"
#include "partitions.h"

static void readWrite(FakeDrive& f, int seed) {
    ScsiDisk d(f);
    CHECK(d.init() == 0);
    CHECK(d.sectorSize() == f.bs && d.size() == f.blocks * f.bs);
    CHECK(d.name() == "TEST NVMe Bridge");
    std::mt19937 rng(seed);
    std::vector<uint8_t> model(f.media);
    CachedDevice cache(d, seed % 2 ? 8 : 40);
    const uint64_t base = f.base * f.bs;
    for (int i = 0; i < 1500; i++) {
        size_t len = 1 + rng() % (i % 10 ? 5000 : 900000);
        size_t off = rng() % (model.size() - len);
        std::vector<uint8_t> b(len);
        if (rng() % 2) {
            for (auto& x : b) x = rng();
            // often in several consecutive pieces, which the cache joins
            const size_t cut = rng() % 2 ? rng() % (len + 1) : len;
            CHECK(cache.write(base + off, b.data(), cut) == 0);
            CHECK(cache.write(base + off + cut, b.data() + cut, len - cut) == 0);
            memcpy(&model[off], b.data(), len);
        } else {
            if (rng() % 4 == 0) off = i * 7000 % (model.size() - len);  // roughly sequential
            CHECK(cache.read(base + off, b.data(), len) == 0);
            CHECK(!memcmp(&model[off], b.data(), len));
        }
    }
    CHECK(cache.settle() == 0);
    CHECK(f.media == model);
    CHECK(d.flush() == 0);
}

int main() {
    { FakeDrive f(4 << 20, 512); readWrite(f, 1); }
    { FakeDrive f(4 << 20, 4096); readWrite(f, 2); }
    { FakeDrive f(4 << 20, 512); f.faultEvery = 7; readWrite(f, 3); }       // transient media errors
    { FakeDrive f(4 << 20, 512, 1ull << 33); readWrite(f, 4); }             // 4 TB drive, 16-byte commands
    { FakeDrive f(4 << 20, 512); f.noSync = true; readWrite(f, 5); }
    { FakeDrive f(4 << 20, 512); f.maxUrb = 20000; readWrite(f, 6); }       // phone short of memory
    { FakeDrive f(4 << 20, 512); f.linkEvery = 211; readWrite(f, 8); CHECK(f.taken > 5); }  // a link that is reset now and then
    {   // low-power mode only changes the size of the requests
        FakeDrive f(4 << 20, 512);
        ScsiDisk d(f);
        CHECK(d.init() == 0);
        for (size_t i = 0; i < f.media.size(); i++) f.media[i] = (uint8_t)(i * 7 + i / 512);
        std::vector<uint8_t> b(1 << 20);
        ScsiDisk::gentle = true;
        CHECK(d.read(4096, b.data(), b.size()) == 0 && !memcmp(b.data(), &f.media[4096], b.size()));
        CHECK(d.write(1 << 20, b.data(), b.size()) == 0 && !memcmp(b.data(), &f.media[1 << 20], b.size()));
        ScsiDisk::gentle = false;
    }
    {   // a link that is reset all the time is given up, and so is a drive that was unplugged
        FakeDrive f(1 << 20, 512);
        f.linkEvery = 3;
        ScsiDisk d(f);
        CHECK(d.init() == -ENODEV && f.taken == 4);
    }
    {   // hard disk: needs a start command, may fall asleep, is parked on eject
        FakeDrive f(4 << 20, 512);
        f.hdd = true; f.spinning = false; f.notReady = 0;
        readWrite(f, 7);
        CHECK(f.starts == 1);
        ScsiDisk d(f);
        CHECK(d.init() == 0 && d.rotational());
        uint8_t b[512] = {1};
        f.spinning = false;
        CHECK(d.write(0, b, 512) == 0 && f.media[0] == 1 && f.starts == 2);
        d.park();
        CHECK(f.stops == 1 && !f.spinning);
    }
    {   // enclosures that say "no disk" and then "size 0" while the disk starts
        FakeDrive f(1 << 20, 512);
        f.noMedium = 4; f.noSize = 2;
        ScsiDisk d(f);
        CHECK(d.init() == 0 && d.size() == 1 << 20);
        f.noMedium = 1 << 30;
        ScsiDisk empty(f);
        empty.mediumPatienceMs = 600;
        CHECK(empty.init() == -ENOMEDIUM);
    }
    {   // too little power: the disk never starts, or the enclosure doesn't answer at all
        FakeDrive f(1 << 20, 512);
        f.notReady = 1 << 30;
        ScsiDisk d(f);
        d.patienceMs = 1000;
        CHECK(d.init() == -ETIMEDOUT);
        f.silent = true;
        ScsiDisk e(f);
        CHECK(e.init() == -EHOSTDOWN);
    }
    {   // SSDs are never sent a stop command
        FakeDrive f(1 << 20, 512);
        ScsiDisk d(f);
        CHECK(d.init() == 0 && !d.rotational());
        d.park();
        CHECK(f.stops == 0);
    }
    {   // a bad sector ahead of the one asked for must not fail the read
        struct Bad : FakeDrive { using FakeDrive::FakeDrive; } f(4 << 20, 512);
        ScsiDisk d(f);
        CHECK(d.init() == 0);
        struct Holed : BlockDevice {
            BlockDevice& d; int calls = 0;
            explicit Holed(BlockDevice& x) : d(x) {}
            int read(uint64_t o, void* b, size_t n) override { calls++; return o <= 1000000 && o + n > 1000000 ? -EIO : d.read(o, b, n); }
            int write(uint64_t o, const void* b, size_t n) override { calls++; return n == 1536 ? -EIO : d.write(o, b, n); }
            int flush() override { return 0; }
            uint64_t size() const override { return d.size(); }
            uint32_t sectorSize() const override { return d.sectorSize(); }
        } h(d);
        CachedDevice c(h);
        uint8_t b[4096];
        for (uint64_t o = 0; o + 65536 <= 1000000; o += 4096) CHECK(c.read(o, b, 4096) == 0);
        CHECK(h.calls < 16);  // read-ahead works
        CHECK(c.read(1000000, b, 10) == -EIO);
        h.calls = 0;
        for (int i = 0; i < 100; i++) CHECK(c.write(2000384 + i * 4096, b, 4096) == 0);
        CHECK(h.calls == 0 && c.settle() == 0 && h.calls == 1);  // joined into one
        memset(b, 7, sizeof b);
        CHECK(c.read(3000320, b + 2048, 512) == 0);
        CHECK(c.write(3000320, b, 1536) == 0 && c.settle() == -EIO);  // a failed write is reported...
        CHECK(c.read(3000320, b, 512) == 0 && b[0] == 0);              // ...and not kept in the cache
    }
    {
        FakeDrive f(1 << 20, 512);
        ScsiDisk d(f);
        CHECK(d.init() == 0);
        uint8_t b[512] = {};
        f.writeProtect = true;
        CHECK(d.write(0, b, 512) == -EROFS);
        f.writeProtect = false;
        f.faultEvery = 1;
        CHECK(d.read(0, b, 512) == -EIO);  // a dead sector is reported, not hidden
        f.unplugged = true;
        CHECK(d.read(0, b, 512) == -ENODEV);
        CHECK(d.read(100, b, 512) == -EINVAL);
        CHECK(d.read(1 << 20, b, 512) == -EINVAL);
    }
    {   // GPT with one NTFS partition, primary header destroyed: the backup must be used
        FakeDrive f(1 << 20, 512);
        ScsiDisk d(f);
        CHECK(d.init() == 0);
        auto header = [&](size_t lba, uint64_t table) {
            uint8_t* h = &f.media[lba * 512];
            memcpy(h, "EFI PART", 8);
            memcpy(h + 72, &table, 8);
            uint32_t n = 128, e = 128;
            memcpy(h + 80, &n, 4); memcpy(h + 84, &e, 4);
        };
        f.media[510] = 0x55; f.media[511] = 0xAA; f.media[450] = 0xEE;
        header(2047, 2015);
        uint8_t* e = &f.media[2015 * 512];
        e[0] = 1;
        uint64_t first = 256, last = 1279;
        memcpy(e + 32, &first, 8); memcpy(e + 40, &last, 8);
        e[56] = 'D';
        memcpy(&f.media[256 * 512 + 3], "NTFS    ", 8);
        std::vector<Partition> p;
        CHECK(listPartitions(d, p) == 0);
        CHECK(p.size() == 1 && p[0].kind == VolumeKind::Ntfs && p[0].start == 256 * 512 && p[0].size == 1024 * 512 && p[0].label == "D");
    }
    puts("scsi ok");
    return 0;
}
