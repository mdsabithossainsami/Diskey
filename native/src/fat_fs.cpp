// FAT12/16/32 and exFAT, on top of FatFs.
#include <algorithm>
#include <ctime>
#include <list>
#include <map>
#include <strings.h>
#include "fs.h"
#include "ff.h"
#include "diskio.h"

namespace {

struct Slot {
    CachedDevice* dev = nullptr;
    uint32_t sector = 512;  // what the volume was formatted with; the USB bridge may claim otherwise
    bool readOnly = false;
    int error = 0;
};
Slot gSlots[FF_VOLUMES];

constexpr int64_t kFatMaxFile = 0xFFFFFFFFll;
constexpr size_t kMaxOpen = 4;
constexpr size_t kMaxIds = 300000;

class FatFileSystem : public FileSystem {
public:
    ~FatFileSystem() override {
        if (slot_ < 0) return;
        f_mount(nullptr, drive_.c_str(), 0);
        gSlots[slot_] = {};
    }

    int mount(CachedDevice& dev, bool ro) {
        uint8_t boot[512];
        if (int r = dev.read(0, boot, sizeof boot)) return r;
        exfat_ = !memcmp(boot + 3, "EXFAT   ", 8);
        const uint32_t sector = exfat_ ? (boot[108] < 13 ? 1u << boot[108] : 0) : boot[11] | boot[12] << 8;
        if (sector < 512 || sector > 4096 || (sector & (sector - 1))) return -ENOTSUP;
        for (int i = 0; i < FF_VOLUMES && slot_ < 0; i++) if (!gSlots[i].dev) slot_ = i;
        if (slot_ < 0) return -EMFILE;
        ro_ = ro || dev.readOnly();
        gSlots[slot_] = {&dev, sector, ro_, 0};
        drive_ = std::to_string(slot_) + ":";
        if (int r = err(f_mount(&fs_, drive_.c_str(), 1))) return r;
        char label[64] = {};
        if (!f_getlabel(drive_.c_str(), label, nullptr)) label_ = label;
        DWORD free = 0;
        FATFS* fs = nullptr;
        return err(f_getfree(drive_.c_str(), &free, &fs));
    }

    const char* type() const override {
        return fs_.fs_type == FS_EXFAT ? "exFAT" : fs_.fs_type == FS_FAT32 ? "FAT32" : "FAT";
    }

    void info(nfs_info* out) override {
        const uint64_t cluster = (uint64_t)fs_.csize * fs_.ssize;
        *out = {};
        out->total = (uint64_t)(fs_.n_fatent - 2) * cluster;
        out->free = freeBytes();
        out->read_only = ro_;
        out->label = label_.c_str();
    }

    int sync() override {
        if (ro_) return 0;
        const int r = syncOpen();
        const int s = gSlots[slot_].dev->flush();
        return r ? r : s;
    }

    int unmount() override {
        const int r = closeAll();
        const int s = ro_ ? 0 : gSlots[slot_].dev->flush();
        return r ? r : s;
    }

    int list(const char* path, nfs_list_cb cb, void* ctx, bool ids) override {
        if (int r = syncOpen()) return r;
        DIR dir;
        const std::string base = strcmp(path, "/") ? path : "";
        if (int r = err(f_opendir(&dir, full(path).c_str()))) return r;
        int r = 0;
        while (!r) {
            FILINFO f;
            if ((r = err(f_readdir(&dir, &f))) || !f.fname[0]) break;
            nfs_stat st = describe(f);
            if (strpbrk(f.fname, "?/\\")) st.flags |= NFS_UNSUPPORTED;  // damaged name: show it, allow nothing
            else if (ids) st.id = idFor(base + "/" + f.fname);
            r = cb(ctx, f.fname, &st);
        }
        f_closedir(&dir);
        return r;
    }

    int stat(const char* path, nfs_stat* out) override {
        *out = {};
        if (!strcmp(path, "/")) { out->flags = NFS_DIR; return 0; }
        if (int r = syncOpen()) return r;
        FILINFO f;
        if (int r = find(path, &f)) return r;
        *out = describe(f);
        out->id = idFor(path);
        return 0;
    }

    int create(const char* path, bool directory) override {
        int r = changeable(path);
        if (r || (r = validName(path))) return r;
        FILINFO f;
        if (!(r = find(path, &f))) return -EEXIST;
        if (r != -ENOENT) return r;
        if (directory) return err(f_mkdir(full(path).c_str()), ENOSPC);
        FIL file;
        if ((r = err(f_open(&file, full(path).c_str(), FA_WRITE | FA_CREATE_NEW), ENOSPC))) return r;
        return err(f_close(&file));
    }

    int remove(const char* path) override {
        int r = changeable(path);
        if (r || (r = closeAll())) return r;
        FILINFO f;
        if ((r = find(path, &f))) return r;
        if (f.fattrib & AM_RDO) f_chmod(full(path).c_str(), 0, AM_RDO);
        if ((r = err(f_unlink(full(path).c_str()), f.fattrib & AM_DIR ? ENOTEMPTY : EACCES))) return r;
        forget(path);
        return 0;
    }

    int rename(const char* from, const char* to) override {
        int r = changeable(from);
        if (r || (r = changeable(to)) || (r = validName(to)) || (r = closeAll())) return r;
        if (!strcmp(from, to)) return 0;
        FILINFO f;
        if ((r = find(from, &f))) return r;
        // A folder must not be moved into itself or anything beneath it.
        if (f.fattrib & AM_DIR) {
            const DWORD self = firstCluster(from);
            std::string p = to;
            for (size_t s = p.rfind('/'); s && s != std::string::npos; s = p.rfind('/')) {
                p.resize(s);
                if (self && firstCluster(p.c_str()) == self) return -EINVAL;
            }
        }
        if ((r = err(f_rename(full(from).c_str(), full(to).c_str()), ENOSPC))) return r;
        // Ids follow the file to its new name.
        std::vector<std::pair<std::string, uint64_t>> moved;
        each(from, [&](std::map<std::string, uint64_t>::iterator i) { moved.push_back(*i); return ids_.erase(i); });
        for (auto& m : moved) {
            const std::string p = to + m.first.substr(strlen(from));
            ids_[p] = m.second;
            paths_[m.second] = p;
        }
        return 0;
    }

    int64_t read(uint64_t id, int64_t off, void* buf, int64_t len) override {
        if (off < 0 || len < 0) return -EINVAL;
        Open* o;
        if (int r = open(id, false, &o)) return r;
        const int64_t size = f_size(&o->file);
        if (off >= size) return 0;
        len = std::min(len, size - off);
        const int64_t real = std::max<int64_t>(0, std::min<int64_t>(len, (int64_t)o->valid - off));
        for (int64_t done = 0; done < real;) {
            UINT n = 0;
            const UINT want = (UINT)std::min<int64_t>(real - done, 1 << 30);
            int r = seek(o, off + done);
            if (!r) r = err(f_read(&o->file, (char*)buf + done, want, &n));
            if (!r && !n) r = -EIO;
            if (r) { drop(o); return r; }
            done += n;
        }
        memset((char*)buf + real, 0, len - real);
        return len;
    }

    int64_t write(uint64_t id, int64_t off, const void* buf, int64_t len) override {
        if (off < 0 || len < 0) return -EINVAL;
        if (ro_) return -EROFS;
        Open* o;
        if (int r = open(id, true, &o)) return r;
        int r = fits(o, off + len);
        if (r) return r;
        if ((r = fill(o, std::max<uint64_t>(off, f_size(&o->file)))) || (r = put(o, off, buf, len))) return r;
        return len;
    }

    int truncate(uint64_t id, int64_t size) override {
        if (size < 0) return -EINVAL;
        if (ro_) return -EROFS;
        Open* o;
        int r = open(id, true, &o);
        if (r || (r = fits(o, size))) return r;
        if ((uint64_t)size > f_size(&o->file)) return fill(o, size);
        r = seek(o, size);
        if (!r) r = err(f_truncate(&o->file));
        if (r) { drop(o); return r; }
        o->valid = std::min<uint64_t>(o->valid, size);
        return 0;
    }

    int reserve(uint64_t id, int64_t size) override {
        if (size < 0) return -EINVAL;
        if (ro_) return -EROFS;
        Open* o;
        const int r = open(id, true, &o);
        return r ? r : fits(o, size);
    }

    int finish(uint64_t id) override {
        int r = 0;
        for (auto i = open_.begin(); i != open_.end(); ++i) {
            if (i->id != id) continue;
            r = err(f_close(&i->file));
            open_.erase(i);
            break;
        }
        const int s = sync();
        return r ? r : s;
    }

private:
    // FatFs keeps no valid-data length, which exFAT needs: bytes past it read as zero.
    struct Open { uint64_t id; bool writable; uint64_t valid; FIL file; };

    int err(FRESULT r, int denied = EACCES) const {
        switch (r) {
            case FR_OK: return 0;
            case FR_DISK_ERR: case FR_NOT_READY: return gSlots[slot_].error ? gSlots[slot_].error : -EIO;
            case FR_NO_FILE: case FR_NO_PATH: return -ENOENT;
            case FR_INVALID_NAME: return -EINVAL;
            case FR_DENIED: return -denied;
            case FR_EXIST: return -EEXIST;
            case FR_WRITE_PROTECTED: return -EROFS;
            case FR_NO_FILESYSTEM: return -ENOTSUP;
            default: return -EIO;
        }
    }

    std::string full(const char* path) const { return drive_ + path; }

    int find(const char* path, FILINFO* f) {
        if (strchr(path, '\\')) return -EINVAL;  // FatFs would treat it as a separator
        return err(f_stat(full(path).c_str(), f));
    }

    DWORD firstCluster(const char* path) {
        DIR d;
        if (f_opendir(&d, full(path).c_str())) return 0;
        const DWORD c = d.obj.sclust;
        f_closedir(&d);
        return c;
    }

    int changeable(const char* path) const {
        if (ro_) return -EROFS;
        return !strcmp(path, "/") || isWithin(path, "/System Volume Information") ? -EPERM : 0;
    }

    // Windows' naming rules; FatFs alone would silently trim or accept some of these.
    static int validName(const char* path) {
        const char* n = strrchr(path, '/') + 1;
        const size_t len = strlen(n);
        if (!len || n[len - 1] == '.' || n[len - 1] == ' ') return -EINVAL;
        size_t units = 0;
        for (const char* p = n; *p; p++) {
            if ((unsigned char)*p < 0x20 || strchr("\\:*?\"<>|\x7f", *p)) return -EINVAL;
            if ((*p & 0xC0) != 0x80) units += (*p & 0xF8) == 0xF0 ? 2 : 1;
        }
        if (units > 255) return -ENAMETOOLONG;
        const std::string stem(n, strcspn(n, "."));
        for (const char* w : {"con", "prn", "aux", "nul"}) if (!strcasecmp(stem.c_str(), w)) return -EINVAL;
        if (stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9' &&
            (!strncasecmp(stem.c_str(), "com", 3) || !strncasecmp(stem.c_str(), "lpt", 3))) return -EINVAL;
        return 0;
    }

    static nfs_stat describe(const FILINFO& f) {
        nfs_stat s{};
        s.size = f.fattrib & AM_DIR ? 0 : f.fsize;
        if (f.fattrib & AM_DIR) s.flags |= NFS_DIR;
        if (f.fattrib & AM_HID) s.flags |= NFS_HIDDEN;
        if (f.fattrib & AM_SYS) s.flags |= NFS_SYSTEM;
        if (f.fattrib & AM_RDO) s.flags |= NFS_READONLY;
        tm t{};  // FAT stores local time
        t.tm_year = (f.fdate >> 9) + 80;
        t.tm_mon = (f.fdate >> 5 & 15) - 1;
        t.tm_mday = f.fdate & 31;
        t.tm_hour = f.ftime >> 11;
        t.tm_min = f.ftime >> 5 & 63;
        t.tm_sec = (f.ftime & 31) * 2;
        t.tm_isdst = -1;
        s.mtime = f.fdate ? mktime(&t) : 0;
        return s;
    }

    // ---- ids ----
    uint64_t idFor(const std::string& path) {
        auto i = ids_.find(path);
        if (i != ids_.end()) return i->second;
        while (paths_.size() >= kMaxIds) {  // oldest first
            ids_.erase(paths_.begin()->second);
            paths_.erase(paths_.begin());
        }
        const uint64_t id = nextId_++;
        ids_[path] = id;
        paths_[id] = path;
        return id;
    }
    template <class F> void each(const char* path, F f) {  // the path itself and everything beneath it
        const std::string base = path, inside = base + "/";
        auto i = ids_.find(base);
        if (i != ids_.end()) f(i);
        for (i = ids_.lower_bound(inside); i != ids_.end() && !i->first.compare(0, inside.size(), inside);) i = f(i);
    }
    void forget(const char* path) {
        each(path, [&](std::map<std::string, uint64_t>::iterator i) { paths_.erase(i->second); return ids_.erase(i); });
    }

    // ---- open files ----
    int open(uint64_t id, bool write, Open** out) {
        for (auto i = open_.begin(); i != open_.end(); ++i) {
            if (i->id != id) continue;
            if (write && !i->writable) { open_.erase(i); break; }
            open_.splice(open_.begin(), open_, i);
            *out = &open_.front();
            return 0;
        }
        auto p = paths_.find(id);
        if (p == paths_.end()) return -ESTALE;
        if (open_.size() >= kMaxOpen) {
            const int r = err(f_close(&open_.back().file));
            open_.pop_back();
            if (r) return r;
        }
        open_.emplace_front();
        Open& o = open_.front();
        o.id = id;
        o.writable = write;
        const std::string path = full(p->second.c_str());
        const BYTE mode = FA_READ | (write ? FA_WRITE : 0);
        FRESULT r = f_open(&o.file, path.c_str(), mode);
        if (r == FR_DENIED && write && !f_chmod(path.c_str(), 0, AM_RDO)) r = f_open(&o.file, path.c_str(), mode);
        if (r) {
            open_.pop_front();
            return r == FR_NO_FILE ? -ESTALE : err(r);
        }
        o.valid = f_size(&o.file);
        if (exfat_) {  // f_open leaves the directory entry in the shared buffer
            uint64_t v = 0;
            for (int i = 7; i >= 0; i--) v = v << 8 | fs_.dirbuf[40 + i];
            o.valid = std::min(o.valid, v);
        }
        *out = &o;
        return 0;
    }
    void drop(Open* o) {  // after an error; keeps what was written so far
        f_close(&o->file);
        for (auto i = open_.begin(); i != open_.end(); ++i) if (&*i == o) { open_.erase(i); return; }
    }
    int syncOpen() {
        int r = 0;
        for (auto& o : open_) if (o.writable) if (int s = err(f_sync(&o.file))) r = s;
        return r;
    }
    int closeAll() {
        const int r = syncOpen();
        open_.clear();
        return r;
    }

    // While a fragmented exFAT file is growing, FatFs keeps part of its cluster chain only in
    // memory, and following the chain from the start would go wrong. Write it out first.
    int seek(Open* o, uint64_t to) {
        if (exfat_ && to != f_tell(&o->file) && (o->file.obj.n_frag || o->file.obj.stat == 3))
            if (int r = err(f_sync(&o->file))) return r;
        return err(f_lseek(&o->file, to));
    }

    uint64_t freeBytes() const { return (uint64_t)fs_.free_clst * fs_.csize * fs_.ssize; }

    int fits(Open* o, int64_t end) const {
        if (!exfat_ && end > kFatMaxFile) return -EFBIG;
        const uint64_t cluster = (uint64_t)fs_.csize * fs_.ssize;
        const uint64_t have = (f_size(&o->file) + cluster - 1) / cluster, need = (end + cluster - 1) / cluster;
        return need > have && need - have > fs_.free_clst ? -ENOSPC : 0;
    }

    int put(Open* o, uint64_t off, const void* buf, int64_t len) {
        for (int64_t done = 0; done < len;) {
            UINT n = 0;
            const UINT want = (UINT)std::min<int64_t>(len - done, 1 << 30);
            int r = seek(o, off + done);
            if (!r) r = err(f_write(&o->file, (const char*)buf + done, want, &n));
            if (!r && n < want) r = -ENOSPC;
            if (r) { drop(o); return r; }
            done += n;
        }
        o->valid = std::max<uint64_t>(o->valid, off + len);
        return 0;
    }

    // Writes real zeros from the end of the valid data up to `end`.
    int fill(Open* o, uint64_t end) {
        static const std::vector<uint8_t> zero(1 << 20);
        while (o->valid < end)
            if (int r = put(o, o->valid, zero.data(), std::min<uint64_t>(zero.size(), end - o->valid))) return r;
        return 0;
    }

    int slot_ = -1;
    bool ro_ = false, exfat_ = false;
    FATFS fs_{};
    std::string drive_, label_;
    std::list<Open> open_;
    std::map<std::string, uint64_t> ids_;
    std::map<uint64_t, std::string> paths_;
    uint64_t nextId_ = 1;
};

}  // namespace

int mountFat(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out) {
    auto fs = std::make_unique<FatFileSystem>();
    const int r = fs->mount(dev, readOnly);
    if (!r) out = std::move(fs);
    return r;
}

// ---- the disk functions FatFs calls ----
extern "C" {

DSTATUS disk_status(BYTE d) {
    return !gSlots[d].dev ? STA_NOINIT : gSlots[d].readOnly ? STA_PROTECT : 0;
}
DSTATUS disk_initialize(BYTE d) { return disk_status(d); }

DRESULT disk_read(BYTE d, BYTE* buf, LBA_t sector, UINT count) {
    Slot& s = gSlots[d];
    const int r = s.dev->read(sector * s.sector, buf, (size_t)count * s.sector);
    if (r) s.error = r;
    return r ? RES_ERROR : RES_OK;
}
DRESULT disk_write(BYTE d, const BYTE* buf, LBA_t sector, UINT count) {
    Slot& s = gSlots[d];
    const int r = s.readOnly ? -EROFS : s.dev->write(sector * s.sector, buf, (size_t)count * s.sector);
    if (r) s.error = r;
    return r ? RES_ERROR : RES_OK;
}
DRESULT disk_ioctl(BYTE d, BYTE cmd, void* buf) {
    Slot& s = gSlots[d];
    switch (cmd) {
        case CTRL_SYNC: return RES_OK;  // FileSystem::sync() flushes the drive
        case GET_SECTOR_COUNT: *static_cast<LBA_t*>(buf) = s.dev->size() / s.sector; return RES_OK;
        case GET_SECTOR_SIZE: *static_cast<WORD*>(buf) = (WORD)s.sector; return RES_OK;
        case GET_BLOCK_SIZE: *static_cast<DWORD*>(buf) = 1; return RES_OK;
        default: return RES_PARERR;
    }
}

DWORD get_fattime(void) {
    const time_t now = time(nullptr);
    tm t{};
    localtime_r(&now, &t);
    if (t.tm_year < 80) return 1 << 21 | 1 << 16;
    return (DWORD)(t.tm_year - 80) << 25 | (DWORD)(t.tm_mon + 1) << 21 | (DWORD)t.tm_mday << 16 |
           (DWORD)t.tm_hour << 11 | (DWORD)t.tm_min << 5 | (DWORD)t.tm_sec >> 1;
}

}
