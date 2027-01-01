// Runs the USB code against a real Linux USB stack (see usb.sh), where the kernel's own storage
// driver holds the drive just as it does on a phone. Usage: usbtest /dev/bus/usb/BBB/DDD uas|bot MODE
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <random>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include "bitlocker.h"
#include "fs.h"
#include "partitions.h"
#include "usbfs.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s (r=%d errno=%d)\n", __FILE__, __LINE__, #c, r, errno); exit(1); } } while (0)

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int r = 0;
    CHECK(argc == 4);
    const bool uas = !strcmp(argv[2], "uas");
    const std::string mode = argv[3];
    const int fd = open(argv[1], O_RDWR);
    CHECK(fd >= 0);
    uint8_t desc[4096];
    const int n = (int)pread(fd, desc, sizeof desc, 0);
    int in = 0, out = 0;
    for (int i = 0; i + 2 <= n && desc[i] >= 2; i += desc[i]) if (desc[i + 1] == 5) (desc[i + 2] & 0x80 ? in : out) = desc[i + 2];

    // What Android's claimInterface(force) does
    usbdevfs_ioctl off{0, USBDEVFS_DISCONNECT, nullptr};
    ioctl(fd, USBDEVFS_IOCTL, &off);
    int iface = 0;
    r = ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface);
    CHECK(!r);

    std::unique_ptr<UsbfsTransport> t;
    if (uas) t = std::make_unique<UasTransport>(fd, 0);
    else t = std::make_unique<UsbfsTransport>(fd, 0, 0, in, out);
    r = t->start();
    CHECK(!r);
    int resets = 0;
    ScsiDisk d(*t);
    d.trace = [&](const char* s) { if (strstr(s, "was reset")) resets++; else if (mode != "reset") printf("  %s\n", s); };
    r = d.init();
    CHECK(!r);
    printf("%s, %llu bytes, sector %u, %s\n", d.name().c_str(), (unsigned long long)d.size(), d.sectorSize(), d.rotational() ? "hard disk" : "ssd");

    if (mode == "bitlocker") {  // the way from the plug to the files, with the password
        std::vector<Partition> p;
        r = listPartitions(d, p);
        CHECK(!r && !p.empty());
        int locked = 0;
        for (auto& x : p) {
            printf("  partition kind %d, %llu bytes\n", (int)x.kind, (unsigned long long)x.size);
            if (x.kind != VolumeKind::BitLocker) continue;
            SliceDevice s(d, x.start, x.size);
            BitLockerVolume b(s);
            r = b.load();
            CHECK(!r && !b.protectors().empty());
            r = b.unlockPassword(u"wrong");
            CHECK(r == -EACCES);
            r = b.unlockPassword(u"anaconda");
            CHECK(!r);
            CachedDevice cache(b);
            std::unique_ptr<FileSystem> fs;
            r = mountFileSystem(cache, true, fs);
            CHECK(!r);
            printf("  unlocked: %s\n", fs->type());
            fs->unmount();
            locked++;
        }
        CHECK(locked);
        printf("PASS\n");
        return 0;
    }
    if (mode == "bad") {  // sector 2048 can't be read
        std::vector<uint8_t> b(4096);
        r = d.read(2048 * 512, b.data(), 4096);
        CHECK(r == -EIO);
        r = d.read(0, b.data(), 4096);
        CHECK(!r);
        printf("PASS\n");
        return 0;
    }

    // Resets the port from outside, as the phone does when the link misbehaves
    std::atomic<bool> stop{false};
    std::thread trouble([&] {
        const int other = mode == "reset" ? open(argv[1], O_RDWR) : -1;
        while (other >= 0 && !stop) { usleep(700000); ioctl(other, USBDEVFS_RESET, 0); }
    });
    std::mt19937 rng(7);
    const uint32_t bs = d.sectorSize();
    std::vector<uint8_t> model(24 << 20), b;
    for (auto& x : model) x = (uint8_t)rng();
    r = d.write(0, model.data(), model.size());
    CHECK(!r);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(9);
    int ops = 0;
    size_t bytes = 0;
    for (; std::chrono::steady_clock::now() < end; ops++) {
        const size_t len = bs * (1 + rng() % (ops % 8 ? 16 : 2000000 / bs));
        const size_t off = rng() % ((model.size() - len) / bs) * bs;
        b.resize(len);
        bytes += len;
        if (rng() % 3 == 0) {
            for (auto& x : b) x = (uint8_t)rng();
            r = d.write(off, b.data(), len);
            CHECK(!r);
            memcpy(&model[off], b.data(), len);
            if (rng() % 4 == 0) { r = d.flush(); CHECK(!r); }
        } else {
            r = d.read(off, b.data(), len);
            CHECK(!r && !memcmp(b.data(), &model[off], len));
        }
        if (mode == "reset") usleep(2000);
    }
    stop = true;
    trouble.join();
    b.resize(model.size());
    r = d.read(0, b.data(), b.size());
    CHECK(!r && b == model);
    CHECK((mode == "reset") == (resets > 3));
    printf("%d operations, %zu MB, %d resets survived\nPASS\n", ops, bytes >> 20, resets);
    return 0;
}
