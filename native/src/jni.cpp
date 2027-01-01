// Bridges com.nvmefs.app.Native to the storage stack. Objects are referred to by small
// integer handles, so a stale handle after unplugging is an error rather than a crash.
#include <jni.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <atomic>
#include <unistd.h>
#include <map>
#include <mutex>
#include <string>
#include "bitlocker.h"
#include "mbedtls/platform_util.h"
#include "fs.h"
#include "partitions.h"
#include "usbfs.h"

namespace {

std::mutex gTraceLock;
std::string gTrace;
void trace(const char* line) {
    std::lock_guard<std::mutex> g(gTraceLock);
    static std::string last;
    if (last == line) return;  // a disk that is starting says the same thing for a while
    last = line;
    if (gTrace.size() < 16000) gTrace.append(line) += '\n';
}

struct Disk {
    struct Part { ScsiDisk* unit; Partition p; };
    std::unique_ptr<UsbTransport> usb;
    std::vector<std::unique_ptr<ScsiDisk>> units;  // more than one in docks with several bays
    std::vector<Part> parts;
    bool otherWay = false;  // there is another way to talk to this drive, so don't insist
    explicit Disk(std::unique_ptr<UsbTransport> t) : usb(std::move(t)) {}

    int open() {
        const int last = usb->maxLun();
        int first = -ENOMEDIUM;
        for (int lun = 0; lun <= last; lun++) {
            auto d = std::make_unique<ScsiDisk>(*usb, (uint8_t)lun);
            d->trace = trace;
            if (otherWay) d->reclaims = 1;
            if (last) d->mediumPatienceMs = 0;  // card readers report every empty slot
            std::vector<Partition> found;
            int r = d->init();
            if (!r) r = listPartitions(*d, found);
            if (r) {
                if (first == -ENOMEDIUM) first = r;
                if (r == -ENODEV) return r;
                continue;  // an empty bay or slot
            }
            for (auto& p : found) parts.push_back({d.get(), p});
            units.push_back(std::move(d));
        }
        return units.empty() ? first : 0;
    }
};

struct Volume {
    std::shared_ptr<Disk> disk;
    std::unique_ptr<SliceDevice> slice;
    std::unique_ptr<BitLockerVolume> bitlocker;
    std::unique_ptr<CachedDevice> cache;
    std::unique_ptr<FileSystem> fs;
    int diskId = 0;
    ~Volume() { if (fs) fs->unmount(); }
};

std::mutex gLock;  // the filesystem libraries keep global state
std::atomic<int> gWaiting{0};  // calls the user is waiting for
struct Guard {
    Guard() { gWaiting++; gLock.lock(); gWaiting--; }
    ~Guard() { gLock.unlock(); }
};
std::map<int, std::shared_ptr<Disk>> gDisks;
std::map<int, std::unique_ptr<Volume>> gVolumes;
int gNext = 1;

void fail(JNIEnv* env, int err) {
    jclass c = env->FindClass("com/nvmefs/app/FsException");
    auto e = (jthrowable)env->NewObject(c, env->GetMethodID(c, "<init>", "(I)V"), (jint)(err < 0 ? -err : err));
    env->Throw(e);
}

std::string bytes(JNIEnv* env, jbyteArray a) {
    std::string s(env->GetArrayLength(a), '\0');
    env->GetByteArrayRegion(a, 0, (jsize)s.size(), reinterpret_cast<jbyte*>(&s[0]));
    return s;
}

jbyteArray toJava(JNIEnv* env, const std::string& s) {
    jbyteArray a = env->NewByteArray((jsize)s.size());
    if (a) env->SetByteArrayRegion(a, 0, (jsize)s.size(), reinterpret_cast<const jbyte*>(s.data()));
    return a;
}

std::u16string utf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = s[i];
        const int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        uint32_t v = n == 1 ? c : c & (0x7F >> n);
        for (int k = 1; k < n && i + k < s.size(); k++) v = v << 6 | (s[i + k] & 63);
        if (v >= 0x10000) {
            o += (char16_t)(0xD800 + ((v - 0x10000) >> 10));
            o += (char16_t)(0xDC00 + ((v - 0x10000) & 0x3FF));
        } else {
            o += (char16_t)v;
        }
        i += n;
    }
    return o;
}

FileSystem* volume(JNIEnv* env, jint id) {
    auto it = gVolumes.find(id);
    if (it == gVolumes.end()) { fail(env, EBADF); return nullptr; }
    return it->second->fs.get();
}

std::string record(const nfs_stat* s, const char* name) {
    return std::to_string((int64_t)s->id) + '\t' + std::to_string(s->size) + '\t' + std::to_string(s->mtime) +
           '\t' + std::to_string(s->flags) + '\t' + name;
}

}  // namespace

#define FN(ret, name) extern "C" JNIEXPORT ret JNICALL Java_com_nvmefs_app_Native_##name
#define LOCK Guard guard
#define VOLUME(v, id, ret) FileSystem* v = volume(env, id); if (!v) return ret

// Failed USB commands since the last call. Never waits for a drive.
FN(jbyteArray, takeTrace)(JNIEnv* env, jobject) {
    std::string t;
    { std::lock_guard<std::mutex> g(gTraceLock); t.swap(gTrace); }
    return toJava(env, t);
}

FN(void, setGentle)(JNIEnv*, jobject, jboolean on) { ScsiDisk::gentle = on; }

// Like unplugging and plugging in again, but the power stays on.
FN(void, resetPort)(JNIEnv*, jobject, jint fd) { ioctl(fd, USBDEVFS_RESET, 0); }

FN(jint, openDisk)(JNIEnv* env, jobject, jint fd, jint iface, jint alternate, jint in, jint out, jboolean uas) {
    // Not locked: a hard disk can take a minute, and other drives stay usable meanwhile.
    std::shared_ptr<Disk> d;
    int r = 0;
    const bool otherWay = UasTransport(fd, iface).offered();
    for (int i = 0; i < 2; i++) {
        std::unique_ptr<UsbfsTransport> t;
        if (uas) t = std::make_unique<UasTransport>(fd, iface);
        else t = std::make_unique<UsbfsTransport>(fd, iface, alternate, in, out);
        r = t->start();
        if (r == -EBUSY || r == -ESHUTDOWN) r = t->reclaim();
        if (r) break;
        if (i) {  // the phone's own driver may have left the bridge mid-command
            t->massStorageReset();
            t->clearHalt(true);
            t->clearHalt(false);
        }
        d = std::make_shared<Disk>(std::move(t));
        d->otherWay = otherWay;
        r = d->open();
        if (otherWay || (r != -EIO && r != -EHOSTDOWN)) break;
    }
    if (r) { fail(env, r); return 0; }
    LOCK;
    gDisks[gNext] = d;
    return gNext++;
}

// Call after unmounting everything: stops a hard disk's motor before it is unplugged.
FN(void, park)(JNIEnv*, jobject, jint id) {
    LOCK;
    auto it = gDisks.find(id);
    if (it != gDisks.end()) for (auto& u : it->second->units) { u->flush(); u->park(); }
}

FN(void, closeDisk)(JNIEnv*, jobject, jint id) {
    LOCK;
    for (auto it = gVolumes.begin(); it != gVolumes.end();)
        it = it->second->diskId == id ? gVolumes.erase(it) : std::next(it);
    gDisks.erase(id);
}

FN(jbyteArray, describeDisk)(JNIEnv* env, jobject, jint id) {
    LOCK;
    auto it = gDisks.find(id);
    if (it == gDisks.end()) { fail(env, ENODEV); return nullptr; }
    uint64_t total = 0;
    bool rotational = false;
    for (auto& u : it->second->units) { total += u->size(); rotational |= u->rotational(); }
    std::string s = it->second->units[0]->name() + '\t' + std::to_string(total) + '\t' + (rotational ? '1' : '0');
    for (auto& [unit, p] : it->second->parts) {
        std::string label = p.label;
        for (char& c : label) if (c == '\t' || c == '\n') c = ' ';
        s += '\n' + std::to_string(p.size) + '\t' + std::to_string((int)p.kind) + '\t' + label;
    }
    return toJava(env, s);
}

FN(jbyteArray, protectors)(JNIEnv* env, jobject, jint id, jint part) {
    LOCK;
    auto it = gDisks.find(id);
    if (it == gDisks.end()) { fail(env, ENODEV); return nullptr; }
    if (part < 0 || part >= (jint)it->second->parts.size()) { fail(env, EINVAL); return nullptr; }
    const auto& [unit, p] = it->second->parts[part];
    SliceDevice slice(*unit, p.start, p.size);
    BitLockerVolume bl(slice);
    if (int r = bl.load()) { fail(env, r); return nullptr; }
    std::string s;
    for (auto& x : bl.protectors()) s += std::to_string(x.type) + '\t' + x.id + '\n';
    return toJava(env, s);
}

FN(jint, mount)(JNIEnv* env, jobject, jint id, jint part, jint keyType, jbyteArray jsecret, jboolean ro) {
    std::string secret = bytes(env, jsecret);
    LOCK;
    auto it = gDisks.find(id);
    if (it == gDisks.end()) { fail(env, ENODEV); return 0; }
    if (part < 0 || part >= (jint)it->second->parts.size()) { fail(env, EINVAL); return 0; }
    const auto& [unit, p] = it->second->parts[part];
    auto v = std::make_unique<Volume>();
    v->disk = it->second;
    v->diskId = id;
    v->slice = std::make_unique<SliceDevice>(*unit, p.start, p.size);
    BlockDevice* top = v->slice.get();
    int r = 0;
    if (p.kind == VolumeKind::BitLocker) {
        v->bitlocker = std::make_unique<BitLockerVolume>(*v->slice);
        r = v->bitlocker->load();
        if (!r && keyType == 1) {
            std::u16string pw = utf16(secret);
            r = v->bitlocker->unlockPassword(pw);
            if (!pw.empty()) mbedtls_platform_zeroize(&pw[0], pw.size() * 2);
        } else if (!r) {
            r = keyType == 2 ? v->bitlocker->unlockRecoveryKey(secret)
              : keyType == 3 ? v->bitlocker->unlockClearKey() : -EACCES;
        }
        top = v->bitlocker.get();
    }
    if (!secret.empty()) mbedtls_platform_zeroize(&secret[0], secret.size());
    if (!r) {
        v->cache = std::make_unique<CachedDevice>(*top);
        r = mountFileSystem(*v->cache, ro, v->fs);
    }
    if (r) { fail(env, r); return 0; }
    gVolumes[gNext] = std::move(v);
    return gNext++;
}

FN(void, unmount)(JNIEnv* env, jobject, jint id) {
    LOCK;
    auto it = gVolumes.find(id);
    if (it == gVolumes.end()) return;
    auto fs = std::move(it->second->fs);
    const int r = fs->unmount();
    fs.reset();
    gVolumes.erase(it);
    if (r) fail(env, r);
}

FN(jbyteArray, volumeInfo)(JNIEnv* env, jobject, jint id) {
    LOCK;
    VOLUME(v, id, nullptr);
    nfs_info i;
    v->info(&i);
    return toJava(env, std::to_string(i.total) + '\t' + std::to_string(i.free) + '\t' +
                       std::to_string(i.read_only) + '\t' + std::to_string(i.note) + '\t' + v->type() + '\t' + i.label);
}

FN(void, sync)(JNIEnv* env, jobject, jint id) {
    LOCK;
    VOLUME(v, id, );
    if (int r = v->sync()) fail(env, r);
}

FN(jbyteArray, list)(JNIEnv* env, jobject, jint id, jbyteArray jpath) {
    const std::string path = bytes(env, jpath);
    LOCK;
    VOLUME(v, id, nullptr);
    std::string out;
    int r = v->list(path.c_str(), [](void* c, const char* name, const nfs_stat* s) {
        auto& o = *static_cast<std::string*>(c);
        if (!o.empty()) o += '\0';
        o += record(s, name);
        return 0;
    }, &out);
    if (r) { fail(env, r); return nullptr; }
    return toJava(env, out);
}

// For folder sizes: "bytes TAB files", then the name of each subfolder. Runs in the background,
// so it lets everything else go first.
FN(jbyteArray, usage)(JNIEnv* env, jobject, jint id, jbyteArray jpath) {
    const std::string path = bytes(env, jpath);
    struct Sum { uint64_t bytes = 0, files = 0; std::string dirs; } sum;
    for (int i = 0; i < 1000 && gWaiting; i++) usleep(1000);
    LOCK;
    VOLUME(v, id, nullptr);
    int r = v->list(path.c_str(), [](void* c, const char* name, const nfs_stat* s) {
        auto& t = *static_cast<Sum*>(c);
        if (s->flags & NFS_LINK) return 0;
        if (s->flags & NFS_DIR) { t.dirs += '\0'; t.dirs += name; }
        else { t.bytes += s->size; t.files++; }
        return 0;
    }, &sum, false);
    if (r) { fail(env, r); return nullptr; }
    return toJava(env, std::to_string(sum.bytes) + '\t' + std::to_string(sum.files) + sum.dirs);
}

FN(jbyteArray, stat)(JNIEnv* env, jobject, jint id, jbyteArray jpath) {
    const std::string path = bytes(env, jpath);
    LOCK;
    VOLUME(v, id, nullptr);
    nfs_stat s;
    if (int r = v->stat(path.c_str(), &s)) { fail(env, r); return nullptr; }
    return toJava(env, record(&s, path.c_str() + path.rfind('/') + 1));
}

FN(void, create)(JNIEnv* env, jobject, jint id, jbyteArray jpath, jboolean dir) {
    const std::string path = bytes(env, jpath);
    LOCK;
    VOLUME(v, id, );
    if (int r = v->create(path.c_str(), dir)) fail(env, r);
}

FN(void, delete)(JNIEnv* env, jobject, jint id, jbyteArray jpath) {
    const std::string path = bytes(env, jpath);
    LOCK;
    VOLUME(v, id, );
    if (int r = v->remove(path.c_str())) fail(env, r);
}

FN(void, rename)(JNIEnv* env, jobject, jint id, jbyteArray jfrom, jbyteArray jto) {
    const std::string from = bytes(env, jfrom), to = bytes(env, jto);
    LOCK;
    VOLUME(v, id, );
    if (int r = v->rename(from.c_str(), to.c_str())) fail(env, r);
}

FN(jint, read)(JNIEnv* env, jobject, jint id, jlong file, jlong off, jbyteArray buf, jint len) {
    if (len < 0 || len > env->GetArrayLength(buf)) { fail(env, EINVAL); return 0; }
    std::vector<uint8_t> tmp(len);
    int64_t n;
    {
        LOCK;
        VOLUME(v, id, 0);
        n = v->read((uint64_t)file, off, tmp.data(), len);
    }
    if (n < 0) { fail(env, (int)n); return 0; }
    env->SetByteArrayRegion(buf, 0, (jsize)n, reinterpret_cast<jbyte*>(tmp.data()));
    return (jint)n;
}

FN(void, write)(JNIEnv* env, jobject, jint id, jlong file, jlong off, jbyteArray buf, jint len) {
    if (len < 0 || len > env->GetArrayLength(buf)) return fail(env, EINVAL);
    std::vector<uint8_t> tmp(len);
    env->GetByteArrayRegion(buf, 0, len, reinterpret_cast<jbyte*>(tmp.data()));
    LOCK;
    VOLUME(v, id, );
    const int64_t n = v->write((uint64_t)file, off, tmp.data(), len);
    if (n < 0) fail(env, (int)n);
}

FN(void, truncate)(JNIEnv* env, jobject, jint id, jlong file, jlong size) {
    LOCK;
    VOLUME(v, id, );
    if (int r = v->truncate((uint64_t)file, size)) fail(env, r);
}

FN(void, reserve)(JNIEnv* env, jobject, jint id, jlong file, jlong size) {
    LOCK;
    VOLUME(v, id, );
    if (int r = v->reserve((uint64_t)file, size)) fail(env, r);
}

FN(void, finish)(JNIEnv* env, jobject, jint id, jlong file) {
    LOCK;
    VOLUME(v, id, );
    if (int r = v->finish((uint64_t)file)) fail(env, r);
}

#ifdef IMAGE_VIEWER  // debug builds only
#include "../tests/fake_drive.h"

extern "C" JNIEXPORT jint JNICALL Java_com_nvmefs_app_DriveImage_open(JNIEnv* env, jobject, jbyteArray jpath) {
    FILE* f = fopen(bytes(env, jpath).c_str(), "rb");
    if (!f) { fail(env, errno); return 0; }
    fseeko(f, 0, SEEK_END);
    auto drive = std::make_unique<FakeDrive>((size_t)ftello(f), 512);
    drive->hdd = true;
    rewind(f);
    const size_t n = fread(drive->media.data(), 1, drive->media.size(), f);
    fclose(f);
    auto d = std::make_shared<Disk>(std::move(drive));
    LOCK;
    const int r = n ? d->open() : -EIO;
    if (r) { fail(env, r); return 0; }
    gDisks[gNext] = d;
    return gNext++;
}
#endif
