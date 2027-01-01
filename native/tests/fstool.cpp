// Host-side test driver. Works on disk images, never on real drives.
//   fstool sha    <img> <pw|rp|clear|none> <secret>         SHA-256 of the decrypted volume
//   fstool stress <img> <pw|rp|clear|none> <secret> <seed> <ops>
//   fstool format <img> <pw|rp|clear> <secret> <plain-ntfs-or-exfat-img>
//   fstool ls     <img> <pw|rp|clear|none> <secret>
//   fstool sums   <img> none -                              SHA-256 of every file
//   fstool fill   <img> none -                              behaviour when the volume is full
//   fstool crash  <img> none -                              stops in the middle of a change
//   fstool put    <img> none - <path> <offset> <length>     overwrites part of a file with 'x'
// stress writes a sha256sum list of the final contents to $MANIFEST if set.
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "bitlocker.h"
#include "mbedtls/sha256.h"
#include "fs.h"
#include "partitions.h"

using Bytes = std::vector<uint8_t>;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define OK(e) do { long long r_ = (e); if (r_ < 0) { printf("FAIL %s:%d %s -> %s\n", __FILE__, __LINE__, #e, strerror((int)-r_)); exit(1); } } while (0)

class FileDevice : public BlockDevice {
public:
    FileDevice(const char* path, bool rw) : fd_(open(path, rw ? O_RDWR : O_RDONLY)), ro_(!rw) {
        if (fd_ < 0) { perror(path); exit(1); }
        struct stat st;
        fstat(fd_, &st);
        size_ = st.st_size;
    }
    ~FileDevice() override { close(fd_); }
    int read(uint64_t off, void* b, size_t n) override {
        if (int r = checkRange(off, n)) return r;
        return pread(fd_, b, n, off) == (ssize_t)n ? 0 : -EIO;
    }
    int write(uint64_t off, const void* b, size_t n) override {
        if (int r = checkRange(off, n)) return r;
        return pwrite(fd_, b, n, off) == (ssize_t)n ? 0 : -EIO;
    }
    int flush() override { return 0; }
    uint64_t size() const override { return size_; }
    uint32_t sectorSize() const override { return 512; }
    bool readOnly() const override { return ro_; }
private:
    int fd_;
    bool ro_;
    uint64_t size_;
};

static std::u16string utf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        uint8_t c = s[i];
        uint32_t v = c < 0x80 ? c : c < 0xE0 ? c & 31 : c & 15;
        int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : 3;
        for (int k = 1; k < n; k++) v = v << 6 | (s[i + k] & 63);
        o += (char16_t)v;
        i += n;
    }
    return o;
}

struct Stack {
    FileDevice file;
    std::unique_ptr<BitLockerVolume> bl;
    std::unique_ptr<CachedDevice> cache;
    Stack(const char* img, const std::string& mode, const std::string& secret, bool rw) : file(img, rw) {
        BlockDevice* top = &file;
        if (mode != "none") {
            bl = std::make_unique<BitLockerVolume>(file);
            OK(bl->load());
            int r = mode == "pw" ? bl->unlockPassword(utf16(secret))
                  : mode == "rp" ? bl->unlockRecoveryKey(secret) : bl->unlockClearKey();
            if (r) { printf("unlock: %s\n", strerror(-r)); exit(2); }
            top = bl.get();
        }
        cache = std::make_unique<CachedDevice>(*top);
    }
    // A fresh cache over the same unlocked volume; repeating the key derivation is slow.
    void dropCache() { cache = std::make_unique<CachedDevice>(bl ? (BlockDevice&)*bl : file); }
    std::unique_ptr<FileSystem> mount(bool ro) {
        std::unique_ptr<FileSystem> v;
        int r = mountFileSystem(*cache, ro, v);
        if (r) { printf("mount: %s\n", strerror(-r)); exit(3); }
        return v;
    }
};

static std::string hex(mbedtls_sha256_context& c) {
    uint8_t h[32];
    mbedtls_sha256_finish(&c, h);
    char s[65];
    for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", h[i]);
    return s;
}

static std::string sha(const Bytes& b) {
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, b.data(), b.size());
    return hex(c);
}

static std::string sha(BlockDevice& d) {
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    Bytes b(1 << 20);
    for (uint64_t o = 0; o < d.size(); o += b.size()) {
        size_t n = std::min<uint64_t>(b.size(), d.size() - o);
        OK(d.read(o, b.data(), n));
        mbedtls_sha256_update(&c, b.data(), n);
    }
    return hex(c);
}

struct Item { std::string name; nfs_stat st; };
static std::vector<Item> list(FileSystem* v, const std::string& p) {
    std::vector<Item> out;
    OK(v->list(p.c_str(), [](void* c, const char* n, const nfs_stat* s) {
        ((std::vector<Item>*)c)->push_back({n, *s});
        return 0;
    }, &out));
    return out;
}

// Reference model: path -> contents (nullptr for directories).
using Model = std::map<std::string, std::unique_ptr<Bytes>>;

static void verify(FileSystem* v, const Model& m) {
    size_t seen = 0;
    std::function<void(const std::string&)> walk = [&](const std::string& dir) {
        for (auto& i : list(v, dir)) {
            const std::string p = dir + "/" + i.name;
            auto it = m.find(p);
            if (it == m.end()) { printf("FAIL unexpected entry %s\n", p.c_str()); exit(1); }
            seen++;
            if (i.st.flags & NFS_DIR) { CHECK(!it->second); walk(p); continue; }
            CHECK(it->second);
            CHECK(i.st.size == it->second->size());
            Bytes b(i.st.size + 1);
            CHECK(v->read(i.st.id, 0, b.data(), b.size()) == (int64_t)i.st.size);
            b.pop_back();
            if (b != *it->second) { printf("FAIL contents differ: %s\n", p.c_str()); exit(1); }
        }
    };
    walk("/__test");
    CHECK(seen == m.size());
}

static void stress(const char* img, const std::string& mode, const std::string& secret, int seed, int ops) {
    std::mt19937 rng(seed);
    auto rnd = [&](size_t n) { return (size_t)(rng() % n); };
    Model m;
    std::vector<std::string> before;
    size_t total = 0;
    int reconnects = 0;
    auto s = std::make_unique<Stack>(img, mode, secret, true);
    auto v = s->mount(false);
    nfs_info info;
    v->info(&info);
    CHECK(!info.read_only);
    const std::string type = v->type();
    const bool ext = type[1] == 'x' && type[0] == 'e' && type[2] == 't', ntfs = type == "NTFS";
    for (auto& i : list(v.get(), "/")) before.push_back(i.name);
    OK(v->create("/__test", 1));
    const uint64_t freeAtStart = (v->info(&info), info.free);
    const size_t budget = std::min<uint64_t>(freeAtStart / 3, 24u << 20);

    auto idOf = [&](const std::string& p) { nfs_stat st; OK(v->stat(p.c_str(), &st)); return st.id; };
    auto pick = [&](int want) -> std::string {  // 0 file, 1 directory (may be the root), 2 any
        std::vector<std::string> c;
        if (want == 1) c.push_back("/__test");
        for (auto& e : m) if (want == 2 || (want == 1) == !e.second) c.push_back(e.first);
        return c.empty() ? "" : c[rnd(c.size())];
    };
    const char* stems[] = {"file", "ছবি", "A long name with spaces", "naïve", "emoji😀", "report.final"};
    auto fresh = [&] { return pick(1) + "/" + stems[rnd(6)] + std::to_string(rng() % 100000) + ".dat"; };

    for (int op = 0; op < ops; op++) {
        const size_t k = rnd(100);
        if (k < 25) {
            std::string p = fresh();
            if (m.count(p) || p.size() > 900) continue;
            OK(v->create(p.c_str(), 0));
            CHECK(v->create(p.c_str(), 0) == -EEXIST);
            m[p] = std::make_unique<Bytes>();
        } else if (k < 32) {
            std::string p = fresh();
            if (m.count(p) || p.size() > 900) continue;
            OK(v->create(p.c_str(), 1));
            m[p] = nullptr;
        } else if (k < 65) {
            std::string p = pick(0);
            if (p.empty()) continue;
            Bytes& f = *m[p];
            const size_t off = rnd(4) ? rnd(f.size() + 1) : rnd(f.size() + 100000);
            const size_t len = rnd(3) ? rnd(3000) + 1 : rnd(700000) + 1;
            const size_t end = std::max(f.size(), off + len);
            if (total - f.size() + end > budget) continue;
            Bytes d(len);
            for (auto& b : d) b = rng();
            CHECK(v->write(idOf(p), off, d.data(), len) == (int64_t)len);
            total += end - f.size();
            f.resize(end);
            std::copy(d.begin(), d.end(), f.begin() + off);
        } else if (k < 75) {
            std::string p = pick(0);
            if (p.empty()) continue;
            Bytes& f = *m[p];
            const size_t n = rnd(2) ? rnd(f.size() + 1) : rnd(400000);
            if (total - f.size() + n > budget) continue;
            if (f.empty()) OK(v->reserve(idOf(p), n));  // only ever used on new, empty files
            if (!ntfs || !f.empty()) OK(v->truncate(idOf(p), n));
            total = total - f.size() + n;
            f.resize(n);
        } else if (k < 88) {
            std::string from = pick(2), to = fresh();
            if (from.empty() || m.count(to) || to.size() > 900) continue;
            const bool inside = to.compare(0, from.size() + 1, from + "/") == 0;
            const int r = v->rename(from.c_str(), to.c_str());
            if (inside) { CHECK(r == -EINVAL); continue; }
            OK(r);
            Model next;
            for (auto& e : m) {
                const bool under = e.first == from || e.first.compare(0, from.size() + 1, from + "/") == 0;
                next[under ? to + e.first.substr(from.size()) : e.first] = std::move(e.second);
            }
            m = std::move(next);
        } else if (k < 97) {
            std::string p = pick(2);
            if (p.empty()) continue;
            auto next = std::next(m.find(p));
            const bool full = next != m.end() && next->first.compare(0, p.size() + 1, p + "/") == 0;
            const int r = v->remove(p.c_str());
            if (!m[p] && full) { CHECK(r == -ENOTEMPTY); continue; }
            OK(r);
            if (m[p]) total -= m[p]->size();
            m.erase(p);
        } else {  // reconnect the drive
            verify(v.get(), m);
            OK(v->unmount());
            if (reconnects++ % 20) s->dropCache();
            else s = std::make_unique<Stack>(img, mode, secret, true);
            v = s->mount(false);
        }
    }
    // Rules Windows relies on
    OK(v->create("/__test/Case.txt", 0));
    if (ext) {
        OK(v->create("/__test/case.TXT", 0));
        OK(v->remove("/__test/case.TXT"));
        CHECK(v->create("/lost+found/x", 0) == -EPERM);
    } else CHECK(v->create("/__test/case.TXT", 0) == -EEXIST);
    OK(v->rename("/__test/Case.txt", "/__test/CASE.txt"));
    bool renamed = false;
    for (auto& i : list(v.get(), "/__test")) renamed |= i.name == "CASE.txt";
    CHECK(renamed);
    uint64_t stale = idOf("/__test/CASE.txt");
    OK(v->remove("/__test/CASE.txt"));
    char c = 0;
    CHECK(v->write(stale, 0, &c, 1) < 0);
    if (!ext) {
        CHECK(v->create("/__test/a:b", 0) == -EINVAL);
        CHECK(v->create("/__test/con", 0) == -EINVAL);
        CHECK(v->create("/__test/dot.", 0) == -EINVAL);
        CHECK(v->create("/System Volume Information/x", 0) == -EPERM);
    }
    CHECK(v->remove("/$MFT") < 0);
    CHECK(v->remove("/") < 0);
    verify(v.get(), m);
    OK(v->unmount());

    s = std::make_unique<Stack>(img, mode, secret, false);
    v = s->mount(true);
    CHECK(v->create("/__test/nope", 0) == -EROFS);
    verify(v.get(), m);
    std::vector<std::string> after;
    for (auto& i : list(v.get(), "/")) if (i.name != "__test") after.push_back(i.name);
    CHECK(after == before);
    OK(v->unmount());
    if (const char* path = getenv("MANIFEST")) {
        FILE* f = fopen(path, "w");
        for (auto& e : m) if (e.second) fprintf(f, "%s  .%s\n", sha(*e.second).c_str(), e.first.c_str());
        fclose(f);
    }

    // Deleting everything must give all the space back.
    s = std::make_unique<Stack>(img, mode, secret, true);
    v = s->mount(false);
    if (getenv("CLEAN")) {
        for (auto it = m.rbegin(); it != m.rend(); ++it) OK(v->remove(it->first.c_str()));
        v->info(&info);
        CHECK(info.free + (1u << 20) > freeAtStart);
        m.clear();
        verify(v.get(), m);
    }
    OK(v->unmount());
    printf("ok %s entries=%zu bytes=%zu\n", type.c_str(), m.size(), total);
}

// Copies a freshly formatted NTFS image into the encrypted volume, marking the clusters that
// BitLocker keeps for itself as used, as Windows does with its FVE files.
static void format(const char* img, const std::string& mode, const std::string& secret, const char* plain) {
    Stack s(img, mode, secret, true);
    FileDevice src(plain, false);
    CHECK(src.size() <= s.bl->size());
    Bytes b(src.size());
    OK(src.read(0, b.data(), b.size()));
    auto le = [&](size_t o, int n) { uint64_t v = 0; while (n--) v = v << 8 | b[o + n]; return v; };
    size_t cl, run = 0, bitmap, base = 0;
    const bool exfat = !memcmp(&b[3], "EXFAT", 5);
    if (exfat) {  // the allocation bitmap is a file listed in the root directory
        cl = (size_t)1 << (b[108] + b[109]);
        base = le(88, 4) << b[108];
        size_t e = base + (le(96, 4) - 2) * cl;
        while (b[e] != 0x81) e += 32;
        bitmap = base + (le(e + 20, 4) - 2) * cl;
    } else {
    cl = le(11, 2) * b[13];
    const size_t rec = (int8_t)b[64] < 0 ? (size_t)1 << -(int8_t)b[64] : b[64] * cl;
    size_t a = le(48, 8) * cl + 6 * rec;  // MFT record 6 is $Bitmap
    for (a += le(a + 20, 2); le(a, 4) != 0x80; a += le(a + 4, 4)) CHECK(le(a, 4) != 0xFFFFFFFF);
    CHECK(b[a + 8]);
    run = a + le(a + 32, 2);
    bitmap = le(run + 1 + (b[run] & 15), b[run] >> 4) * cl;
    }
    Bytes zero(cl);
    std::vector<size_t> hidden;
    for (size_t o = 0; o + cl <= b.size(); o += cl) {
        const int r = s.bl->write(o, &b[o], cl);
        if (r == -EPERM) {
            CHECK(!memcmp(&b[o], zero.data(), cl));
            CHECK(o >= base && (o - base) % cl == 0);
            b[bitmap + (o - base) / cl / 8] |= 1 << ((o - base) / cl % 8);
            hidden.push_back(o);
        } else OK(r);
    }
    CHECK(!hidden.empty());
    const size_t len = (b.size() / cl / 8 + cl) / cl * cl;
    OK(s.bl->write(bitmap, &b[bitmap], len));
    printf("ok hidden=%zu\n", hidden.size() * cl);
}

static void sums(FileSystem* v, const std::string& dir) {
    for (auto& i : list(v, dir.empty() ? "/" : dir)) {
        const std::string p = dir + "/" + i.name;
        if (i.st.flags & (NFS_LINK | NFS_UNSUPPORTED) || i.name == "lost+found") continue;
        if (i.st.flags & NFS_DIR) { sums(v, p); continue; }
        Bytes b(i.st.size);
        // odd piece sizes, so reads don't line up with blocks
        for (size_t o = 0; o < b.size();) {
            const int64_t n = v->read(i.st.id, o, &b[o], std::min<size_t>(b.size() - o, 777777));
            CHECK(n > 0);
            o += n;
        }
        printf("%s  .%s\n", sha(b).c_str(), p.c_str());
    }
}

// Filling the volume must end in a clean error, leave earlier files intact and give space back.
static void fill(const char* img) {
    Stack s(img, "none", "-", true);
    auto v = s.mount(false);
    nfs_info i;
    v->info(&i);
    const uint64_t before = i.free;
    Bytes keep(300000, 'k'), junk(1 << 20, 'j'), got(300000);
    nfs_stat st;
    OK(v->create("/keep", false));
    OK(v->stat("/keep", &st));
    OK(v->write(st.id, 0, keep.data(), keep.size()));
    const uint64_t keepId = st.id;
    OK(v->create("/big", false));
    OK(v->stat("/big", &st));
    CHECK(v->reserve(st.id, before * 2) < 0);
    int64_t r = 0, off = 0;
    while ((r = v->write(st.id, off, junk.data(), junk.size())) > 0) off += r;
    CHECK(r == -ENOSPC);
    CHECK((uint64_t)off + (4u << 20) > before);
    for (int k = 0; k < 3000 && !r; k++) r = v->create(("/f" + std::to_string(k)).c_str(), k & 1);
    OK(v->finish(st.id));
    CHECK(v->read(keepId, 0, got.data(), got.size()) == (int64_t)got.size() && got == keep);
    OK(v->remove("/big"));
    OK(v->sync());
    v->info(&i);
    CHECK(i.free + (2u << 20) > before);
    OK(v->unmount());
    printf("ok full after %lld bytes\n", (long long)off);
}

int main(int argc, char** argv) {
    if (argc < 5) return 64;
    const std::string cmd = argv[1], mode = argv[3], secret = argv[4];
    if (cmd == "sha") {
        Stack s(argv[2], mode, secret, false);
        puts(sha(s.bl ? (BlockDevice&)*s.bl : s.file).c_str());
    } else if (cmd == "stress") {
        stress(argv[2], mode, secret, atoi(argv[5]), atoi(argv[6]));
    } else if (cmd == "format") {
        format(argv[2], mode, secret, argv[5]);
    } else if (cmd == "sums") {
        Stack s(argv[2], mode, secret, false);
        auto v = s.mount(true);
        sums(v.get(), "");
        OK(v->unmount());
    } else if (cmd == "fill") {
        fill(argv[2]);
    } else if (cmd == "crash") {
        Stack s(argv[2], mode, secret, true);
        auto v = s.mount(false);
        nfs_stat st;
        Bytes b(5000000, 'c');
        OK(v->create("/unfinished", false));
        OK(v->stat("/unfinished", &st));
        OK(v->write(st.id, 0, b.data(), b.size()));
        _exit(0);
    } else if (cmd == "put") {
        Stack s(argv[2], mode, secret, true);
        auto v = s.mount(false);
        nfs_stat st;
        Bytes b(atoll(argv[7]), 'x');
        OK(v->stat(argv[5], &st));
        OK(v->write(st.id, atoll(argv[6]), b.data(), b.size()));
        OK(v->finish(st.id));
        OK(v->unmount());
    } else if (cmd == "ls") {
        Stack s(argv[2], mode, secret, argc > 5);
        auto v = s.mount(argc <= 5);  // any extra argument: open for writing
        nfs_info i;
        v->info(&i);
        printf("%s label='%s' total=%llu free=%llu ro=%d note=%d\n", v->type(), i.label, (unsigned long long)i.total,
               (unsigned long long)i.free, i.read_only, i.note);
        for (auto& e : list(v.get(), "/")) printf("%2x %10llu %s\n", e.st.flags, (unsigned long long)e.st.size, e.name.c_str());
        OK(v->unmount());
    }
    return 0;
}
