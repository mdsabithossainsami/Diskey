// One interface over every filesystem the app can open. Not thread-safe: callers must hold one
// global lock, since the libraries underneath keep global state. Paths are UTF-8, absolute and
// '/'-separated. Calls return 0 (or a byte count) or a negative errno.
#pragma once
#include <memory>
#include <string>
#include "block_device.h"
#include "ntfs_fs.h"

class FileSystem {
public:
    virtual ~FileSystem() = default;
    virtual const char* type() const = 0;
    virtual void info(nfs_info* out) = 0;
    virtual int sync() = 0;
    virtual int unmount() = 0;  // must be called before destruction, once

    // File ids from list() and stat() stay valid until the file is deleted. Pass ids = false
    // when they aren't needed: FAT has no inode numbers, so handing them out costs memory.
    virtual int list(const char* path, nfs_list_cb cb, void* ctx, bool ids = true) = 0;
    virtual int stat(const char* path, nfs_stat* out) = 0;
    virtual int create(const char* path, bool directory) = 0;
    virtual int remove(const char* path) = 0;  // directories must be empty
    virtual int rename(const char* from, const char* to) = 0;

    virtual int64_t read(uint64_t id, int64_t off, void* buf, int64_t len) = 0;
    virtual int64_t write(uint64_t id, int64_t off, const void* buf, int64_t len) = 0;
    virtual int truncate(uint64_t id, int64_t size) = 0;
    // Called before a large copy: fails early if it can't fit, and may set the file's size.
    virtual int reserve(uint64_t id, int64_t size) = 0;
    virtual int finish(uint64_t id) = 0;  // after the last write; sync() still has to follow
};

// Detects the format and opens it. `dev` must outlive the result.
int mountFileSystem(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out);

int mountFat(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out);
int mountExt(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out);

// True if `path` is `dir` or lies beneath it, ignoring ASCII case.
bool isWithin(const char* path, const char* dir);
