// Small C API over libntfs-3g. Not thread-safe: callers must hold one global lock.
// Paths are UTF-8, absolute, '/'-separated. Functions return 0 or a negative errno.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void* ctx;
    uint64_t size;
    uint32_t sector_size;
    int read_only;
    int (*read)(void* ctx, uint64_t off, void* buf, uint32_t len);
    int (*write)(void* ctx, uint64_t off, const void* buf, uint32_t len);
    int (*flush)(void* ctx);
} nfs_device;

typedef struct nfs_volume nfs_volume;

enum {
    NFS_NOTE_HIBERNATED = 1,   // Windows is hibernated or used Fast Startup
    NFS_NOTE_NEEDS_CHECK = 2,  // ext: fsck has to repair it first
    NFS_NOTE_FEATURE = 3,      // ext: uses a feature this app can only read
};

enum {
    NFS_DIR = 1, NFS_LINK = 2,
    NFS_UNSUPPORTED = 4,  // contents only Windows can decode (EFS, CompactOS, cloud-only)
    NFS_HIDDEN = 8, NFS_SYSTEM = 16, NFS_READONLY = 32,
};

typedef struct {
    uint64_t id;
    uint64_t size;
    int64_t mtime;  // Unix seconds
    uint32_t flags;
} nfs_stat;

typedef struct {
    uint64_t total, free;
    int read_only;
    int note;  // why it is read-only, see NFS_NOTE_*
    const char* label;
} nfs_info;

typedef int (*nfs_list_cb)(void* ctx, const char* name, const nfs_stat* st);

int nfs_mount(const nfs_device* dev, int read_only, nfs_volume** out);
int nfs_unmount(nfs_volume* v);
int nfs_sync(nfs_volume* v);
void nfs_get_info(nfs_volume* v, nfs_info* out);

int nfs_list(nfs_volume* v, const char* path, nfs_list_cb cb, void* ctx);
int nfs_stat_path(nfs_volume* v, const char* path, nfs_stat* out);
int nfs_create(nfs_volume* v, const char* path, int directory);
int nfs_delete(nfs_volume* v, const char* path);  // directories must be empty
int nfs_rename(nfs_volume* v, const char* from, const char* to);

// File access by id. No inode stays open between calls: libntfs-3g corrupts metadata if
// the same file is open twice.
int64_t nfs_read(nfs_volume* v, uint64_t id, int64_t off, void* buf, int64_t len);
int64_t nfs_write(nfs_volume* v, uint64_t id, int64_t off, const void* buf, int64_t len);
int nfs_truncate(nfs_volume* v, uint64_t id, int64_t size);
int nfs_reserve(nfs_volume* v, uint64_t id, int64_t size);  // allocate before a large copy
int nfs_finish(nfs_volume* v, uint64_t id);                 // after the last write

#ifdef __cplusplus
}
#endif
