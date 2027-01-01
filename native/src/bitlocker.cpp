#include "bitlocker.h"
#include <algorithm>
#include <cstdio>
#include "mbedtls/aes.h"
#include "mbedtls/ccm.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

namespace {
constexpr uint64_t kMetadataArea = 64 * 1024;
constexpr size_t kMetadataHeader = 112;
constexpr uint16_t kStateEncrypted = 4;
constexpr uint32_t kStretchRounds = 0x100000;

enum EntryType : uint16_t { kEntryVmk = 2, kEntryFvek = 3 };
enum ValueType : uint16_t { kValueKey = 1, kValueStretch = 3, kValueCcm = 5, kValueVmk = 8 };
enum Method : uint16_t {
    kCbc128Diffuser = 0x8000, kCbc256Diffuser = 0x8001, kCbc128 = 0x8002, kCbc256 = 0x8003,
    kXts128 = 0x8004, kXts256 = 0x8005,
};

const uint8_t kGuidNormal[16] = {0x3b, 0xd6, 0x67, 0x49, 0x29, 0x2e, 0xd8, 0x4a,
                                 0x83, 0x99, 0xf6, 0xa3, 0x39, 0xe3, 0xd0, 0x01};
const uint8_t kGuidEow[16] = {0x3b, 0x4d, 0xa8, 0x92, 0x80, 0xdd, 0x0e, 0x4d,
                              0x9e, 0x4e, 0xb1, 0xe3, 0x28, 0x4e, 0xae, 0xd8};

uint16_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t le32(const uint8_t* p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
uint64_t le64(const uint8_t* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = v >> (8 * i); }

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

std::string guidText(const uint8_t* g) {
    char s[37];
    snprintf(s, sizeof s, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", le32(g), le16(g + 4),
             le16(g + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return s;
}

struct Entry {
    uint16_t type, value;
    const uint8_t* data;
    size_t size;
};

// Iterates the length-prefixed records used throughout the metadata.
bool nextEntry(const uint8_t*& p, const uint8_t* end, Entry& e) {
    if (end - p < 8) return false;
    const size_t n = le16(p);
    if (n < 8 || n > (size_t)(end - p)) return false;
    e = {le16(p + 2), le16(p + 4), p + 8, n - 8};
    p += n;
    return true;
}

// Decrypts a wrapped key; the authentication tag is what tells a right key from a wrong one.
bool unwrap(const uint8_t key[32], const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (size < 28 + 12) return false;
    mbedtls_ccm_context c;
    mbedtls_ccm_init(&c);
    std::vector<uint8_t> plain(size - 28);
    bool ok = !mbedtls_ccm_setkey(&c, MBEDTLS_CIPHER_ID_AES, key, 256) &&
              !mbedtls_ccm_auth_decrypt(&c, plain.size(), data, 12, nullptr, 0, data + 28,
                                        plain.data(), data + 12, 16);
    mbedtls_ccm_free(&c);
    // The plaintext is itself a key record: 8-byte header, 4-byte method, key bytes.
    if (ok && le16(plain.data()) <= plain.size() && le16(plain.data()) > 12 &&
        le16(&plain[4]) == kValueKey) {
        out.assign(plain.begin() + 12, plain.begin() + le16(plain.data()));
    } else {
        ok = false;
    }
    mbedtls_platform_zeroize(plain.data(), plain.size());
    return ok;
}

void stretch(const uint8_t initial[32], const uint8_t salt[16], uint8_t out[32]) {
    uint8_t block[88] = {};
    memcpy(block + 32, initial, 32);
    memcpy(block + 64, salt, 16);
    for (uint32_t i = 0; i < kStretchRounds; i++) {
        put64(block + 80, i);
        uint8_t h[32];
        mbedtls_sha256(block, sizeof block, h, 0);
        memcpy(block, h, 32);
    }
    memcpy(out, block, 32);
    mbedtls_platform_zeroize(block, sizeof block);
}

uint32_t rotl(uint32_t v, int n) { return n ? v << n | v >> (32 - n) : v; }

// The "Elephant" diffuser of Windows Vista/7 volumes.
void diffuse(uint8_t* buf, size_t len, bool encrypt) {
    static const int ra[4] = {9, 0, 13, 0}, rb[4] = {0, 10, 0, 25};
    const int n = (int)(len / 4), mask = n - 1;
    std::vector<uint32_t> d(n);
    for (int i = 0; i < n; i++) d[i] = le32(buf + 4 * i);
    if (encrypt) {
        for (int c = 0; c < 5; c++)
            for (int i = n - 1; i >= 0; i--) d[i] -= d[(i - 2) & mask] ^ rotl(d[(i - 5) & mask], ra[i & 3]);
        for (int c = 0; c < 3; c++)
            for (int i = n - 1; i >= 0; i--) d[i] -= d[(i + 2) & mask] ^ rotl(d[(i + 5) & mask], rb[i & 3]);
    } else {
        for (int c = 0; c < 3; c++)
            for (int i = 0; i < n; i++) d[i] += d[(i + 2) & mask] ^ rotl(d[(i + 5) & mask], rb[i & 3]);
        for (int c = 0; c < 5; c++)
            for (int i = 0; i < n; i++) d[i] += d[(i - 2) & mask] ^ rotl(d[(i - 5) & mask], ra[i & 3]);
    }
    for (int i = 0; i < n; i++)
        for (int b = 0; b < 4; b++) buf[4 * i + b] = d[i] >> (8 * b);
}
}  // namespace

struct BitLockerVolume::State {
    std::vector<uint8_t> meta;  // records only, headers stripped
    std::vector<Protector> protectors;
    uint32_t unit = 512;  // encryption sector
    uint16_t method = 0;
    bool fullyEncrypted = false, trusted = true, unlocked = false;
    uint64_t encryptedSize = 0, headerSize = 0, headerOffset = 0;
    uint64_t areas[3] = {};
    mbedtls_aes_context enc, dec, tweak;
    mbedtls_aes_xts_context xtsEnc, xtsDec;
    State() {
        mbedtls_aes_init(&enc); mbedtls_aes_init(&dec); mbedtls_aes_init(&tweak);
        mbedtls_aes_xts_init(&xtsEnc); mbedtls_aes_xts_init(&xtsDec);
    }
    ~State() {
        mbedtls_aes_free(&enc); mbedtls_aes_free(&dec); mbedtls_aes_free(&tweak);
        mbedtls_aes_xts_free(&xtsEnc); mbedtls_aes_xts_free(&xtsDec);
    }
    bool xts() const { return method == kXts128 || method == kXts256; }
    bool diffuser() const { return method == kCbc128Diffuser || method == kCbc256Diffuser; }
};

BitLockerVolume::BitLockerVolume(BlockDevice& parent) : parent_(parent), s_(new State) {}
BitLockerVolume::~BitLockerVolume() = default;

bool BitLockerVolume::probe(const uint8_t b[512]) {
    if (!memcmp(b + 3, "-FVE-FS-", 8)) return true;
    return !memcmp(b + 3, "MSWIN4.1", 8) && !memcmp(b + 424, kGuidNormal, 16);  // BitLocker To Go
}

const std::vector<BitLockerVolume::Protector>& BitLockerVolume::protectors() const {
    return s_->protectors;
}
uint32_t BitLockerVolume::sectorSize() const { return std::max(s_->unit, parent_.sectorSize()); }
bool BitLockerVolume::readOnly() const {
    // Writing while Windows is part-way through converting the drive, or when every copy of
    // the metadata is damaged, could destroy data.
    return parent_.readOnly() || !s_->fullyEncrypted || !s_->trusted;
}

int BitLockerVolume::load() {
    const uint32_t ps = parent_.sectorSize();
    std::vector<uint8_t> boot(std::max<uint32_t>(ps, 512));
    if (int r = parent_.read(0, boot.data(), boot.size())) return r;
    if (!probe(boot.data())) return -EINVAL;

    s_->unit = le16(&boot[11]);
    if (s_->unit != 512 && s_->unit != 1024 && s_->unit != 2048 && s_->unit != 4096) return -ENOTSUP;
    const bool toGo = boot[3] == 'M';
    const uint8_t* guid = &boot[toGo ? 424 : 160];
    const bool eow = !memcmp(guid, kGuidEow, 16);
    if (!eow && memcmp(guid, kGuidNormal, 16)) return -ENOTSUP;  // Windows Vista layout

    std::vector<uint8_t> area(kMetadataArea), good;
    bool verified = false;
    for (int i = 0; i < 3 && !verified; i++) {
        const uint64_t off = le64(guid + 16 + 8 * i);
        if (!off || off % ps || off > size() || size() - off < kMetadataArea) continue;
        if (parent_.read(off, area.data(), area.size())) continue;
        if (memcmp(area.data(), "-FVE-FS-", 8) || le16(&area[10]) != 2) continue;
        const size_t blockSize = (size_t)le16(&area[8]) << 4;
        if (blockSize < kMetadataHeader || blockSize + 8 > area.size()) continue;
        // Windows keeps three copies, each followed by its checksum. Prefer an intact one.
        verified = le32(&area[blockSize + 4]) == crc32(area.data(), blockSize);
        if (verified || good.empty()) good = area;
    }
    if (good.empty()) return -EINVAL;
    s_->trusted = verified;

    const uint8_t* m = good.data();
    s_->fullyEncrypted = le16(m + 12) == kStateEncrypted && le16(m + 14) == kStateEncrypted;
    if (eow && !s_->fullyEncrypted) return -EINPROGRESS;
    s_->encryptedSize = le64(m + 16);
    s_->headerSize = (uint64_t)le32(m + 28) * s_->unit;
    for (int i = 0; i < 3; i++) s_->areas[i] = le64(m + 32 + 8 * i);
    s_->headerOffset = le64(m + 56);
    const uint32_t metaSize = le32(m + 64), metaHeader = le32(m + 72);
    s_->method = le16(m + 64 + 36);
    if (metaHeader != 48 || metaSize < metaHeader || 64 + (uint64_t)metaSize > good.size()) return -EINVAL;
    if (s_->headerOffset % s_->unit || s_->headerOffset > size() ||
        s_->headerSize > size() - s_->headerOffset) return -EINVAL;
    if (s_->method < kCbc128Diffuser || s_->method > kXts256) return -ENOTSUP;
    s_->meta.assign(m + kMetadataHeader, m + 64 + metaSize);

    const uint8_t *p = s_->meta.data(), *end = p + s_->meta.size();
    s_->protectors.clear();
    for (Entry e; nextEntry(p, end, e);)
        if (e.type == kEntryVmk && e.value == kValueVmk && e.size >= 28)
            s_->protectors.push_back({le16(e.data + 26), guidText(e.data)});
    return 0;
}

int BitLockerVolume::unlock(uint16_t type, const uint8_t* initialHash) {
    bool present = false;
    const uint8_t *p = s_->meta.data(), *end = p + s_->meta.size();
    for (Entry e; nextEntry(p, end, e);) {
        if (e.type != kEntryVmk || e.value != kValueVmk || e.size < 28 || le16(e.data + 26) != type) continue;
        present = true;
        uint8_t key[32] = {};
        bool haveKey = false;
        const uint8_t *q = e.data + 28, *qEnd = e.data + e.size;
        std::vector<uint8_t> vmk;
        for (Entry n; nextEntry(q, qEnd, n);) {
            if (n.value == kValueStretch && initialHash && n.size >= 20) {
                stretch(initialHash, n.data + 4, key);
                haveKey = true;
            } else if (n.value == kValueKey && type == kClearKey && n.size >= 36) {
                memcpy(key, n.data + 4, 32);
                haveKey = true;
            } else if (n.value == kValueCcm && haveKey && unwrap(key, n.data, n.size, vmk)) {
                break;
            }
        }
        mbedtls_platform_zeroize(key, sizeof key);
        if (vmk.size() == 32) {
            int r = finishUnlock(vmk.data());
            mbedtls_platform_zeroize(vmk.data(), vmk.size());
            return r;
        }
    }
    return present ? -EACCES : -ENOKEY;
}

int BitLockerVolume::finishUnlock(const uint8_t* vmk) {
    std::vector<uint8_t> fvek;
    const uint8_t *p = s_->meta.data(), *end = p + s_->meta.size();
    for (Entry e; nextEntry(p, end, e);)
        if (e.type == kEntryFvek && e.value == kValueCcm && unwrap(vmk, e.data, e.size, fvek)) break;

    const unsigned bits =
        s_->method == kCbc256Diffuser || s_->method == kCbc256 || s_->method == kXts256 ? 256 : 128;
    const size_t need = s_->diffuser() ? 32 + bits / 8 : s_->xts() ? bits / 4 : bits / 8;
    if (fvek.size() < need) return -EINVAL;
    int r;
    if (s_->xts()) {
        r = mbedtls_aes_xts_setkey_enc(&s_->xtsEnc, fvek.data(), 2 * bits) |
            mbedtls_aes_xts_setkey_dec(&s_->xtsDec, fvek.data(), 2 * bits);
    } else {
        r = mbedtls_aes_setkey_enc(&s_->enc, fvek.data(), bits) |
            mbedtls_aes_setkey_dec(&s_->dec, fvek.data(), bits);
        if (s_->diffuser()) r |= mbedtls_aes_setkey_enc(&s_->tweak, fvek.data() + 32, bits);
    }
    mbedtls_platform_zeroize(fvek.data(), fvek.size());
    s_->unlocked = !r;
    return r ? -EINVAL : 0;
}

int BitLockerVolume::unlockPassword(const std::u16string& password) {
    std::vector<uint8_t> raw;
    for (char16_t c : password) { raw.push_back(c & 0xFF); raw.push_back(c >> 8); }
    uint8_t h[32];
    mbedtls_sha256(raw.data(), raw.size(), h, 0);
    mbedtls_sha256(h, 32, h, 0);
    int r = unlock(kPassword, h);
    if (!raw.empty()) mbedtls_platform_zeroize(raw.data(), raw.size());
    mbedtls_platform_zeroize(h, sizeof h);
    return r;
}

int BitLockerVolume::unlockRecoveryKey(const std::string& text) {
    std::string digits;
    for (char c : text) {
        if (c >= '0' && c <= '9') digits += c;
        else if (c != '-' && c != ' ' && c != '\n') return -EINVAL;
    }
    if (digits.size() != 48) return -EINVAL;
    uint8_t key[16];
    for (int i = 0; i < 8; i++) {
        const int v = std::stoi(digits.substr(6 * i, 6));
        if (v % 11 || v / 11 > 0xFFFF) return -EINVAL;  // each group carries a check digit
        key[2 * i] = (v / 11) & 0xFF;
        key[2 * i + 1] = (v / 11) >> 8;
    }
    uint8_t h[32];
    mbedtls_sha256(key, sizeof key, h, 0);
    int r = unlock(kRecoveryPassword, h);
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(h, sizeof h);
    return r;
}

int BitLockerVolume::unlockClearKey() { return unlock(kClearKey, nullptr); }

// The original start of the volume lives elsewhere on disk because the BitLocker header took
// its place; BitLocker's own areas read back as zeros, exactly as Windows presents them.
BitLockerVolume::Region BitLockerVolume::locate(uint64_t off, uint64_t* phys, uint64_t* run) const {
    *phys = off;
    *run = size() - off;
    if (off < s_->headerSize) {
        *phys = s_->headerOffset + off;
        *run = s_->headerSize - off;
        return Region::Header;
    }
    auto hidden = [&](uint64_t start, uint64_t len) {
        if (!len) return false;
        if (off >= start && off < start + len) { *run = start + len - off; return true; }
        if (off < start) *run = std::min(*run, start - off);
        return false;
    };
    for (uint64_t a : s_->areas)
        if (hidden(a, kMetadataArea)) return Region::Hidden;
    if (hidden(s_->headerOffset, s_->headerSize)) return Region::Hidden;
    if (!s_->fullyEncrypted) {
        if (off >= s_->encryptedSize) return Region::Plain;
        *run = std::min(*run, s_->encryptedSize - off);
    }
    return Region::Data;
}

void BitLockerVolume::crypt(uint64_t phys, uint8_t* buf, size_t len, bool encrypt) const {
    const size_t unit = s_->unit;
    for (size_t pos = 0; pos < len; pos += unit) {
        uint8_t* b = buf + pos;
        const uint64_t off = phys + pos;
        uint8_t iv[16] = {};
        if (s_->xts()) {
            put64(iv, off / unit);
            mbedtls_aes_crypt_xts(encrypt ? &s_->xtsEnc : &s_->xtsDec,
                                  encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, unit, iv, b, b);
            continue;
        }
        uint8_t sectorKey[32];
        if (s_->diffuser()) {
            uint8_t t[16] = {};
            put64(t, off);
            mbedtls_aes_crypt_ecb(&s_->tweak, MBEDTLS_AES_ENCRYPT, t, sectorKey);
            t[15] = 0x80;
            mbedtls_aes_crypt_ecb(&s_->tweak, MBEDTLS_AES_ENCRYPT, t, sectorKey + 16);
        }
        put64(iv, off);
        mbedtls_aes_crypt_ecb(&s_->enc, MBEDTLS_AES_ENCRYPT, iv, iv);
        if (encrypt) {
            if (s_->diffuser()) {
                for (size_t i = 0; i < unit; i++) b[i] ^= sectorKey[i % 32];
                diffuse(b, unit, true);
            }
            mbedtls_aes_crypt_cbc(&s_->enc, MBEDTLS_AES_ENCRYPT, unit, iv, b, b);
        } else {
            mbedtls_aes_crypt_cbc(&s_->dec, MBEDTLS_AES_DECRYPT, unit, iv, b, b);
            if (s_->diffuser()) {
                diffuse(b, unit, false);
                for (size_t i = 0; i < unit; i++) b[i] ^= sectorKey[i % 32];
            }
        }
    }
}

int BitLockerVolume::read(uint64_t off, void* buf, size_t len) {
    if (!s_->unlocked) return -EACCES;
    if (int r = checkRange(off, len)) return r;
    auto* out = static_cast<uint8_t*>(buf);
    while (len) {
        uint64_t phys, run;
        const Region region = locate(off, &phys, &run);
        const size_t n = (size_t)std::min<uint64_t>(len, run);
        if (region == Region::Hidden) {
            memset(out, 0, n);
        } else {
            if (int r = parent_.read(phys, out, n)) return r;
            if (region != Region::Plain) crypt(phys, out, n, false);
        }
        off += n; out += n; len -= n;
    }
    return 0;
}

int BitLockerVolume::write(uint64_t off, const void* buf, size_t len) {
    if (!s_->unlocked) return -EACCES;
    if (readOnly()) return -EROFS;
    if (int r = checkRange(off, len)) return r;
    // Refuse the whole request up front if any of it would land on BitLocker's metadata.
    for (uint64_t at = off, left = len; left;) {
        uint64_t phys, run;
        if (locate(at, &phys, &run) == Region::Hidden) return -EPERM;
        const uint64_t n = std::min(left, run);
        at += n; left -= n;
    }
    auto* in = static_cast<const uint8_t*>(buf);
    std::vector<uint8_t> tmp(std::min<size_t>(len, 512 * 1024));
    while (len) {
        uint64_t phys, run;
        locate(off, &phys, &run);
        const size_t n = (size_t)std::min<uint64_t>(std::min(len, tmp.size()), run);
        memcpy(tmp.data(), in, n);
        crypt(phys, tmp.data(), n, true);
        if (int r = parent_.write(phys, tmp.data(), n)) return r;
        off += n; in += n; len -= n;
    }
    return 0;
}
