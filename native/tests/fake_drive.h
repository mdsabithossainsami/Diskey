// A simulated USB drive held in memory, for scsitest and the debug build's image viewer.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include "scsi_disk.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

struct FakeDrive : UsbTransport {
    std::vector<uint8_t> media;
    uint32_t bs;
    uint64_t base = 0;  // pretend capacity offset, to exercise 64-bit addressing
    uint64_t blocks;
    int notReady = 3, faultEvery = 0, count = 0, resets = 0;
    bool unplugged = false, writeProtect = false, noSync = false;
    bool hdd = false, spinning = true;
    int starts = 0, stops = 0, maxUrb = 1 << 30;
    int noMedium = 0, noSize = 0;  // answers given before the disk is there
    bool silent = false;           // the enclosure has no working power
    int linkEvery = 0, uses = 0, taken = 0;  // resets of the USB link, after which it must be reclaimed
    bool lostLink = false;
    bool link() {
        if (linkEvery && ++uses % linkEvery == 0) { lostLink = true; phase = Cmd; haltIn = haltOut = false; }
        return lostLink;
    }
    int reclaim() override {
        if (unplugged) return -ENODEV;
        taken++;
        lostLink = false;
        attention = true;
        return 0;
    }
    bool attention = false;

    enum { Cmd, In, Out, Status } phase = Cmd;
    std::vector<uint8_t> data;
    size_t pos = 0;
    uint32_t tag = 0, want = 0, moved = 0;
    uint8_t st = 0, key = 0, asc = 0, ascq = 0;
    uint64_t wOff = 0;
    bool haltIn = false, haltOut = false;

    FakeDrive(size_t bytes, uint32_t b, uint64_t claimed = 0) : media(bytes), bs(b), blocks(claimed ? claimed : bytes / b) {
        base = blocks - bytes / b;
    }
    static uint32_t b32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    void fail(uint8_t k, uint8_t a) { st = 1; key = k; asc = a; ascq = 0; }
    bool fault() { return faultEvery && ++count % faultEvery == 0; }

    int bulkOut(const void* d, int len, int) override {
        if (unplugged) return -ENODEV;
        if (silent) return -ETIMEDOUT;
        if (link()) return -ESHUTDOWN;
        if (haltOut) return -EPIPE;
        if (len > maxUrb) return -ENOMEM;
        if (phase == Out) {
            if (st) { haltOut = true; phase = Status; return -EPIPE; }
            memcpy(&media[wOff + pos], d, len);
            pos += len; moved += len;
            if (pos >= want) phase = Status;
            return len;
        }
        auto* c = static_cast<const uint8_t*>(d);
        CHECK(phase == Cmd && len == 31 && !memcmp(c, "USBC", 4));
        memcpy(&tag, c + 4, 4);
        memcpy(&want, c + 8, 4);
        pos = moved = 0; st = 0; data.clear();
        const uint8_t* cdb = c + 15;
        const bool in = c[12] & 0x80;
        uint64_t lba = 0; uint32_t n = 0;
        if (cdb[0] == 0x28 || cdb[0] == 0x2A) { lba = b32(cdb + 2); n = cdb[7] << 8 | cdb[8]; }
        if (cdb[0] == 0x88 || cdb[0] == 0x8A) { lba = (uint64_t)b32(cdb + 2) << 32 | b32(cdb + 6); n = b32(cdb + 10); }
        if (attention && cdb[0] != 0x12 && cdb[0] != 0x03) { attention = false; fail(6, 0x29); phase = !want ? Status : in ? In : Out; return 31; }
        const bool medium = cdb[0] == 0 || cdb[0] == 0x25 || n;
        if (medium && !spinning) { fail(2, 4); ascq = 2; phase = !want ? Status : in ? In : Out; return 31; }
        if (cdb[0] == 0x12 && cdb[1]) {
            CHECK(hdd);
            data.assign(64, 0);
            data[1] = cdb[2];
            if (cdb[2] == 0) { data[3] = 3; data[5] = 0x80; data[6] = 0xB1; } else { data[3] = 60; data[4] = 0x15; data[5] = 0x18; }
            phase = In;
            return 31;
        }
        switch (cdb[0]) {
            case 0x1B: (cdb[4] & 1 ? starts : stops)++; spinning = cdb[4] & 1; break;
            case 0x12: data.assign(36, ' '); data[0] = 0; memcpy(&data[8], "TEST    NVMe Bridge     1.0 ", 28); data[2] = hdd ? 6 : 4; break;
            case 0x00: if (noMedium) { noMedium--; fail(2, 0x3A); } else if (notReady) { notReady--; fail(2, 4); ascq = 1; } break;
            case 0x03: data.assign(18, 0); data[0] = 0x70; data[2] = key; data[12] = asc; data[13] = ascq; break;
            case 0x25: { data.resize(8); if (noSize) { noSize--; data.assign(8, 0); break; } uint64_t l = blocks - 1; uint32_t v = l > 0xFFFFFFFE ? 0xFFFFFFFF : l;
                for (int i = 0; i < 4; i++) { data[i] = v >> (24 - 8 * i); data[4 + i] = bs >> (24 - 8 * i); } break; }
            case 0x9E: { data.assign(32, 0); uint64_t l = blocks - 1;
                for (int i = 0; i < 8; i++) data[i] = l >> (56 - 8 * i);
                for (int i = 0; i < 4; i++) data[8 + i] = bs >> (24 - 8 * i); break; }
            case 0x28: case 0x88:
                CHECK(n * bs == want && lba >= base && lba + n <= blocks);
                if (fault()) { fail(3, 0x11); break; }
                data.assign(&media[(lba - base) * bs], &media[(lba - base) * bs] + want); break;
            case 0x2A: case 0x8A:
                CHECK(n * bs == want && lba >= base && lba + n <= blocks);
                wOff = (lba - base) * bs;
                if (writeProtect) fail(7, 0x27); else if (fault()) fail(3, 0x0C);
                break;
            case 0x35: if (noSync) fail(5, 0x20); break;
            default: fail(5, 0x20);
        }
        phase = !want ? Status : in ? In : Out;
        return 31;
    }
    int bulkIn(void* d, int len, int) override {
        if (unplugged) return -ENODEV;
        if (link()) return -ESHUTDOWN;
        if (haltIn) return -EPIPE;
        if (len > maxUrb) return -ENOMEM;
        if (phase == In) {
            if (st || pos >= data.size()) { haltIn = true; phase = Status; return -EPIPE; }
            int n = std::min<size_t>(len, data.size() - pos);
            memcpy(d, &data[pos], n);
            pos += n; moved += n;
            if (pos >= want) phase = Status;
            return n;
        }
        CHECK(phase == Status && len == 13);
        uint8_t w[13] = {'U', 'S', 'B', 'S'};
        uint32_t res = want - moved;
        memcpy(w + 4, &tag, 4); memcpy(w + 8, &res, 4); w[12] = st;
        memcpy(d, w, 13);
        phase = Cmd;
        return 13;
    }
    int clearHalt(bool in) override { (in ? haltIn : haltOut) = false; return 0; }
    int massStorageReset() override { resets++; phase = Cmd; return 0; }
};
