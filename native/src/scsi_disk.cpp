#include "scsi_disk.h"
#include <algorithm>
#include <chrono>
#include <unistd.h>

namespace {
constexpr uint32_t kMinChunk = 16 * 1024;
constexpr uint32_t kGentleRequest = 64 * 1024;
constexpr int kGentleRestUs = 4000;
constexpr int kProbeTimeoutMs = 20000;

void be16(uint8_t* p, uint32_t v) { p[0] = v >> 8; p[1] = v; }
void be32(uint8_t* p, uint32_t v) { be16(p, v >> 16); be16(p + 2, v); }
void be64(uint8_t* p, uint64_t v) { be32(p, v >> 32); be32(p + 4, (uint32_t)v); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }
void le32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }
uint32_t rdle32(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// The drive was unplugged, or a reset of the USB link gave it back to the phone's own driver
bool gone(int r) { return r == -ENODEV || r == -ESHUTDOWN || r == -EBADF || r == -EBUSY || r == -ENOENT; }
}  // namespace

void ScsiDisk::note(const char* what, int cdb0, int r, const Sense* sense) {
    if (!trace) return;
    char s[96];
    if (sense) snprintf(s, sizeof s, "%s %02X: %d, sense %X/%02X/%02X", what, cdb0, r, sense->key, sense->asc, sense->ascq);
    else snprintf(s, sizeof s, "%s %02X: %d", what, cdb0, r);
    trace(s);
}

std::atomic<bool> ScsiDisk::gentle{false};

int ScsiDisk::lost(int r) {
    good_ = 0;
    if (r == -EBADF || !reclaims || usb_.reclaim()) return -ENODEV;
    reclaims--;
    if (trace) trace("the USB link was reset; carrying on");
    return -EIO;
}

void ScsiDisk::recover() {
    usb_.massStorageReset();
    usb_.clearHalt(true);
    usb_.clearHalt(false);
}

int ScsiDisk::transact(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                       uint32_t* moved, uint8_t* status, int timeoutMs) {
    uint8_t cbw[31] = {'U', 'S', 'B', 'C'};
    const uint32_t tag = tag_++;
    le32(cbw + 4, tag);
    le32(cbw + 8, len);
    cbw[12] = dir == Dir::In ? 0x80 : 0;
    cbw[13] = lun_;
    cbw[14] = (uint8_t)cdbLen;
    memcpy(cbw + 15, cdb, cdbLen);
    *moved = 0;

    int r = usb_.bulkOut(cbw, sizeof cbw, timeoutMs);
    if (r != (int)sizeof cbw) {
        note("command", cdb[0], r);
        if (gone(r)) return lost(r);
        recover();
        return -EIO;
    }

    uint32_t done = 0;
    while (dir != Dir::None && done < len) {
        const int want = (int)std::min<uint32_t>(chunk_, len - done);
        auto* p = static_cast<uint8_t*>(data) + done;
        r = dir == Dir::In ? usb_.bulkIn(p, want, timeoutMs) : usb_.bulkOut(p, want, timeoutMs);
        if (r == -ENOMEM && chunk_ > kMinChunk) {  // nothing was sent yet: ask for less
            chunk_ /= 2;
            continue;
        }
        if (r == -EPIPE) {  // the device ended the data phase early; status follows
            usb_.clearHalt(dir == Dir::In);
            break;
        }
        if (r < 0) {
            note("data", cdb[0], r);
            if (gone(r)) return lost(r);
            recover();
            return -EIO;
        }
        done += r;
        if (r < want) break;
    }

    uint8_t csw[13];
    r = usb_.bulkIn(csw, sizeof csw, timeoutMs);
    if (r == -EPIPE) {
        usb_.clearHalt(true);
        r = usb_.bulkIn(csw, sizeof csw, timeoutMs);
    } else if (r == 0) {
        r = usb_.bulkIn(csw, sizeof csw, timeoutMs);
    }
    if (r != (int)sizeof csw) note("status", cdb[0], r);
    if (gone(r)) return lost(r);
    if (r != (int)sizeof csw || memcmp(csw, "USBS", 4) || rdle32(csw + 4) != tag || csw[12] > 1) {
        recover();
        return -EIO;
    }
    const uint32_t residue = rdle32(csw + 8);
    *moved = std::min(done, residue > len ? 0 : len - residue);
    *status = csw[12];
    if (++good_ >= 16) reclaims = kReclaims;
    return 0;
}

int ScsiDisk::execute(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                      uint32_t* moved, uint8_t* status, uint8_t* sense, int timeoutMs) {
    *moved = 0;
    const int r = usb_.execute(cdb, cdbLen, lun_, dir == Dir::In, data, len, moved, status, sense, timeoutMs);
    if (r == -ENOMEM) return r;  // nothing was sent
    if (r) {
        note("command", cdb[0], r);
        return gone(r) ? lost(r) : -EIO;
    }
    if (++good_ >= 16) reclaims = kReclaims;
    return 0;
}

int ScsiDisk::command(const uint8_t* cdb, int cdbLen, Dir dir, void* data, uint32_t len,
                      uint32_t* moved, Sense* sense, int timeoutMs) {
    uint8_t status = 0;
    uint8_t buf[18] = {};
    uint32_t got = sizeof buf;
    *sense = {};
    int r;
    if (usb_.carriesCommands()) {  // the reason for a failure comes along with it
        r = execute(cdb, cdbLen, dir, data, len, moved, &status, buf, timeoutMs);
        if (r || !status) return r;
        status = 0;
    } else {
        r = transact(cdb, cdbLen, dir, data, len, moved, &status, timeoutMs);
        if (r || !status) return r;
        const uint8_t rs[6] = {0x03, 0, 0, 0, sizeof buf, 0};
        r = transact(rs, 6, Dir::In, buf, sizeof buf, &got, &status, timeoutMs);
        if (r == -ENODEV) return r;
    }
    if (!r && !status && got >= 3) {
        if ((buf[0] & 0x7F) >= 0x72) {  // descriptor format
            sense->key = buf[1] & 0xF; sense->asc = buf[2]; sense->ascq = buf[3];
        } else {
            sense->key = buf[2] & 0xF; sense->asc = buf[12]; sense->ascq = buf[13];
        }
    }
    if (sense->key != 5) note("answer", cdb[0], status, sense);  // 5: a command it doesn't know
    if (sense->key == 7) return -EROFS;
    if (sense->key == 2 && sense->asc == 0x3A) return -ENOMEDIUM;
    return -EIO;
}

// NVMe bridges need a few seconds to power up, hard disks up to a minute on a weak port.
int ScsiDisk::waitReady(int mediumMs) {
    const uint8_t ready[6] = {};
    const uint8_t start[6] = {0x1B, 0, 0, 0, 1, 0};
    Sense sense, ignored;
    uint32_t moved = 0;
    bool started = false;
    const int64_t begin = nowMs();
    for (int other = 0;;) {
        const int r = command(ready, 6, Dir::None, nullptr, 0, &moved, &sense, kProbeTimeoutMs);
        const int64_t passed = nowMs() - begin;
        if (r != -EIO && !(r == -ENOMEDIUM && passed < mediumMs)) return r;
        if (passed >= patienceMs) return sense.key == 2 ? -ETIMEDOUT : -EHOSTDOWN;
        if (sense.key == 6) continue;  // "something changed", reported once
        // Told to start when it asks for it, or once when it doesn't say what it is waiting for
        if (sense.key == 2 && sense.asc == 4 && (sense.ascq == 2 || (sense.ascq == 0 && !started && passed > 2000))) {
            started = true;
            if (command(start, 6, Dir::None, nullptr, 0, &moved, &ignored) == -ENODEV) return -ENODEV;
        } else if (sense.key != 2 && ++other >= 40) {
            return -EHOSTDOWN;
        }
        usleep(250000);
    }
}

void ScsiDisk::detectRotation() {
    Sense sense;
    uint32_t moved = 0;
    uint8_t d[64] = {};
    uint8_t pages[6] = {0x12, 1, 0, 0, sizeof d, 0};
    if (command(pages, 6, Dir::In, d, sizeof d, &moved, &sense, 5000) || moved < 4 || d[1]) return;
    const uint8_t* end = d + std::min<uint32_t>(moved, 4u + d[3]);
    if (std::find(d + 4, const_cast<uint8_t*>(end), 0xB1) == end) return;
    memset(d, 0, sizeof d);
    pages[2] = 0xB1;
    if (command(pages, 6, Dir::In, d, sizeof d, &moved, &sense, 5000) || moved < 6 || d[1] != 0xB1) return;
    rotational_ = (d[4] << 8 | d[5]) > 0x0400;
}

void ScsiDisk::park() {
    if (!rotational_) return;
    const uint8_t stop[6] = {0x1B, 0, 0, 0, 0, 0};
    Sense sense;
    uint32_t moved = 0;
    command(stop, 6, Dir::None, nullptr, 0, &moved, &sense);
}

int ScsiDisk::readCapacity() {
    uint8_t cap[32] = {};
    const uint8_t cap10[10] = {0x25};
    Sense sense;
    uint32_t moved = 0;
    int r;
    if ((r = command(cap10, 10, Dir::In, cap, 8, &moved, &sense))) return r;
    if (moved < 8) return -EIO;
    uint64_t last = rd32(cap);
    blockSize_ = rd32(cap + 4);
    if (last == 0xFFFFFFFF) {
        uint8_t cap16[16] = {0x9E, 0x10};
        be32(cap16 + 10, sizeof cap);
        if ((r = command(cap16, 16, Dir::In, cap, sizeof cap, &moved, &sense))) return r;
        if (moved < 12) return -EIO;
        last = rd64(cap);
        blockSize_ = rd32(cap + 8);
    }
    if (!blockSize_ || !last) return -EIO;
    if (blockSize_ < 512 || blockSize_ > 4096 || (blockSize_ & (blockSize_ - 1))) return -ENOTSUP;
    blocks_ = last + 1;
    return 0;
}

int ScsiDisk::init() {
    Sense sense;
    uint32_t moved = 0;
    uint8_t inq[36] = {};
    const uint8_t inquiry[6] = {0x12, 0, 0, 0, sizeof inq, 0};
    int r;
    for (int i = 0;; i++) {
        const int before = reclaims;
        r = command(inquiry, 6, Dir::In, inq, sizeof inq, &moved, &sense, i ? kProbeTimeoutMs : kProbeTimeoutMs / 2);
        if (r != -EIO || (i && reclaims == before)) break;
    }
    if (r) return r == -EIO ? -EHOSTDOWN : r;
    for (int i = 8; i < 32; i++) name_ += inq[i] >= 0x20 && inq[i] < 0x7F ? (char)inq[i] : ' ';
    for (size_t p; (p = name_.find("  ")) != std::string::npos;) name_.erase(p, 1);
    while (!name_.empty() && name_.back() == ' ') name_.pop_back();

    // Some enclosures call the disk ready before they know its size.
    for (const int64_t begin = nowMs();;) {
        if ((r = waitReady(mediumPatienceMs))) return r;
        if (!(r = readCapacity())) break;
        if (r != -EIO || nowMs() - begin > std::min(patienceMs, 15000)) return r;
        usleep(500000);
    }
    if (inq[2] >= 5) detectRotation();  // older bridges may choke on the question
    return 0;
}

int ScsiDisk::transfer(Dir dir, uint64_t off, uint8_t* buf, size_t len) {
    if (int r = checkRange(off, len)) return r;
    while (len) {
        const bool resting = gentle;
        const uint32_t n = (uint32_t)std::min<size_t>(resting ? std::min(most_, kGentleRequest) : most_, len);
        const uint64_t lba = off / blockSize_;
        const uint32_t count = n / blockSize_;
        uint8_t cdb[16] = {};
        int cdbLen;
        if (lba + count <= 0xFFFFFFFFull) {
            cdb[0] = dir == Dir::In ? 0x28 : 0x2A;
            be32(cdb + 2, (uint32_t)lba);
            be16(cdb + 7, count);
            cdbLen = 10;
        } else {
            cdb[0] = dir == Dir::In ? 0x88 : 0x8A;
            be64(cdb + 2, lba);
            be32(cdb + 10, count);
            cdbLen = 16;
        }
        int r = -EIO;
        for (int attempt = 0; attempt < 6 && r == -EIO; attempt++) {
            if (attempt > 1) usleep(50000 * attempt);  // the first retry is immediate
            Sense sense;
            uint32_t moved = 0;
            r = command(cdb, cdbLen, dir, buf, n, &moved, &sense);
            if (!r && moved != n) r = -EIO;  // never accept a short transfer as complete
            // The disk went to sleep: wake it, then repeat the command.
            if (r == -EIO && sense.key == 2 && waitReady() == -ENODEV) r = -ENODEV;
        }
        if (r == -ENOMEM && most_ > kMinChunk) {
            most_ /= 2;
            continue;
        }
        if (r) return r;
        off += n; buf += n; len -= n;
        if (resting) usleep(kGentleRestUs);
    }
    return 0;
}

int ScsiDisk::read(uint64_t off, void* buf, size_t len) {
    return transfer(Dir::In, off, static_cast<uint8_t*>(buf), len);
}

int ScsiDisk::write(uint64_t off, const void* buf, size_t len) {
    return transfer(Dir::Out, off, static_cast<uint8_t*>(const_cast<void*>(buf)), len);
}

int ScsiDisk::flush() {
    const uint8_t sync[10] = {0x35};
    Sense sense;
    uint32_t moved = 0;
    int r = -EIO;
    // Again after a reset of the link, which says nothing about the disk
    for (int i = 0; i < 4 && r == -EIO && (sense.key == 0 || sense.key == 6); i++)
        r = command(sync, 10, Dir::None, nullptr, 0, &moved, &sense);
    // ILLEGAL REQUEST: the bridge has no cache to flush.
    return r == -EIO && sense.key == 5 ? 0 : r;
}
