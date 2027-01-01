#include "fs.h"
#include <strings.h>
#include "partitions.h"

bool isWithin(const char* path, const char* dir) {
    const size_t n = strlen(dir);
    return !strncasecmp(path, dir, n) && (!path[n] || path[n] == '/');
}

namespace {

class NtfsFileSystem : public FileSystem {
public:
    int mount(CachedDevice& dev, bool ro) {
        nfs_device d{};
        d.ctx = &dev;
        d.size = dev.size();
        d.sector_size = dev.sectorSize();
        d.read_only = dev.readOnly();
        d.read = [](void* c, uint64_t o, void* b, uint32_t n) { return static_cast<CachedDevice*>(c)->read(o, b, n); };
        d.write = [](void* c, uint64_t o, const void* b, uint32_t n) { return static_cast<CachedDevice*>(c)->write(o, b, n); };
        d.flush = [](void* c) { return static_cast<CachedDevice*>(c)->flush(); };
        return nfs_mount(&d, ro, &v_);
    }
    const char* type() const override { return "NTFS"; }
    void info(nfs_info* out) override { nfs_get_info(v_, out); }
    int sync() override { return nfs_sync(v_); }
    int unmount() override { return nfs_unmount(v_); }
    int list(const char* p, nfs_list_cb cb, void* ctx, bool) override { return nfs_list(v_, p, cb, ctx); }
    int stat(const char* p, nfs_stat* out) override { return nfs_stat_path(v_, p, out); }
    int create(const char* p, bool dir) override { return nfs_create(v_, p, dir); }
    int remove(const char* p) override { return nfs_delete(v_, p); }
    int rename(const char* a, const char* b) override { return nfs_rename(v_, a, b); }
    int64_t read(uint64_t id, int64_t o, void* b, int64_t n) override { return nfs_read(v_, id, o, b, n); }
    int64_t write(uint64_t id, int64_t o, const void* b, int64_t n) override { return nfs_write(v_, id, o, b, n); }
    int truncate(uint64_t id, int64_t n) override { return nfs_truncate(v_, id, n); }
    int reserve(uint64_t id, int64_t n) override { return nfs_reserve(v_, id, n); }
    int finish(uint64_t id) override { return nfs_finish(v_, id); }

private:
    nfs_volume* v_ = nullptr;
};

// Hands joined writes to the disk after every operation, and reports it if that fails.
class SettledFileSystem : public FileSystem {
public:
    SettledFileSystem(std::unique_ptr<FileSystem> fs, CachedDevice& dev) : fs_(std::move(fs)), dev_(dev) {}
    const char* type() const override { return fs_->type(); }
    void info(nfs_info* out) override { fs_->info(out); }
    int sync() override { return done(fs_->sync()); }
    int unmount() override { return done(fs_->unmount()); }
    int list(const char* p, nfs_list_cb cb, void* ctx, bool ids) override { return done(fs_->list(p, cb, ctx, ids)); }
    int stat(const char* p, nfs_stat* out) override { return done(fs_->stat(p, out)); }
    int create(const char* p, bool dir) override { return done(fs_->create(p, dir)); }
    int remove(const char* p) override { return done(fs_->remove(p)); }
    int rename(const char* a, const char* b) override { return done(fs_->rename(a, b)); }
    int64_t read(uint64_t id, int64_t o, void* b, int64_t n) override { return done(fs_->read(id, o, b, n)); }
    int64_t write(uint64_t id, int64_t o, const void* b, int64_t n) override { return done(fs_->write(id, o, b, n)); }
    int truncate(uint64_t id, int64_t n) override { return done(fs_->truncate(id, n)); }
    int reserve(uint64_t id, int64_t n) override { return done(fs_->reserve(id, n)); }
    int finish(uint64_t id) override { return done(fs_->finish(id)); }

private:
    template <class T> T done(T r) {
        const int s = dev_.settle();
        return s && r >= 0 ? s : r;
    }
    std::unique_ptr<FileSystem> fs_;
    CachedDevice& dev_;
};

}  // namespace

int mountFileSystem(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out) {
    std::unique_ptr<FileSystem> fs;
    int r;
    switch (probeVolume(dev)) {
        case VolumeKind::Ntfs: {
            auto n = std::make_unique<NtfsFileSystem>();
            r = n->mount(dev, readOnly);
            fs = std::move(n);
            break;
        }
        case VolumeKind::ExFat:
        case VolumeKind::Fat: r = mountFat(dev, readOnly, fs); break;
        case VolumeKind::Ext: r = mountExt(dev, readOnly, fs); break;
        default: r = -ENOTSUP;
    }
    if (r) {
        dev.settle();
        return r;
    }
    out = std::make_unique<SettledFileSystem>(std::move(fs), dev);
    return 0;
}
