// ext2, ext3 and ext4, on top of libext2fs. The flow of each operation follows fuse2fs.
//
// Changes don't go through the journal, so the volume is marked "not clean" while a change is
// under way and clean again after sync(). If the cable is pulled in between, the volume opens
// read-only until fsck has repaired it.
#include <algorithm>
#include <ctime>
#include <random>
#include <unordered_map>
#include <sys/stat.h>
#include "fs.h"
#include "ext2fs/ext2_fs.h"
#include "ext2fs/ext2fs.h"

extern "C" errcode_t ext2fs_run_ext3_journal(ext2_filsys* fs);
extern "C" errcode_t ext2fs_check_ext3_journal(ext2_filsys fs);
extern "C" int journal_enable_debug;
int journal_enable_debug = -1;

namespace {

// ---- libext2fs block I/O over CachedDevice ----
struct Io {
    CachedDevice* dev;
    int error = 0;
    // libext2fs rewrites every bitmap block on each flush, hundreds of MB on a large disk.
    // Remember what is on the disk and skip blocks that didn't change.
    bool bitmaps = false;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> known;
};
Io* gOpening;  // passes the device through libext2fs' open call
struct_io_manager gManager;

Io& io(io_channel c) { return *static_cast<Io*>(c->private_data); }

std::pair<uint64_t, uint64_t> fingerprint(const void* data, size_t n) {
    uint64_t a = 0x9E3779B97F4A7C15, b = 0xC2B2AE3D27D4EB4F, v;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        memcpy(&v, (const char*)data + i, 8);
        a = (a ^ v) * 0xFF51AFD7ED558CCD; a ^= a >> 32;
        b = (b + v) * 0xC4CEB9FE1A85EC53; b ^= b >> 29;
    }
    return {a, b};
}

errcode_t ioOpen(const char* name, int, io_channel* out) {
    auto* c = static_cast<io_channel>(calloc(1, sizeof(struct_io_channel)));
    if (!c) return EXT2_ET_NO_MEMORY;
    c->magic = EXT2_ET_MAGIC_IO_CHANNEL;
    c->manager = &gManager;
    c->name = strdup(name);
    c->block_size = 1024;
    c->refcount = 1;
    c->private_data = gOpening;
    *out = c;
    return 0;
}
errcode_t ioClose(io_channel c) {
    if (--c->refcount > 0) return 0;
    free(c->name);
    free(c);
    return 0;
}
errcode_t ioBlockSize(io_channel c, int n) { c->block_size = n; return 0; }
size_t bytes(io_channel c, int count) { return count < 0 ? (size_t)-(int64_t)count : (size_t)count * c->block_size; }
errcode_t ioRead(io_channel c, unsigned long long blk, int count, void* buf) {
    Io& x = io(c);
    const size_t n = bytes(c, count);
    if (int r = x.dev->read(blk * c->block_size, buf, n)) { x.error = r; return EXT2_ET_SHORT_READ; }
    if (x.bitmaps) for (size_t i = 0; i < n / c->block_size; i++)
        x.known[blk + i] = fingerprint((char*)buf + i * c->block_size, c->block_size);
    return 0;
}
errcode_t ioWrite(io_channel c, unsigned long long blk, int count, const void* buf) {
    Io& x = io(c);
    if (x.bitmaps && count == 1) {
        const auto f = fingerprint(buf, c->block_size);
        auto k = x.known.find(blk);
        if (k != x.known.end() && k->second == f) return 0;
        x.known.erase(blk);
        if (int r = x.dev->write(blk * c->block_size, buf, c->block_size)) { x.error = r; return EXT2_ET_SHORT_WRITE; }
        x.known[blk] = f;
        return 0;
    }
    if (int r = x.dev->write(blk * c->block_size, buf, bytes(c, count))) { x.error = r; return EXT2_ET_SHORT_WRITE; }
    return 0;
}
errcode_t ioRead32(io_channel c, unsigned long blk, int n, void* b) { return ioRead(c, blk, n, b); }
errcode_t ioWrite32(io_channel c, unsigned long blk, int n, const void* b) { return ioWrite(c, blk, n, b); }
errcode_t ioWriteByte(io_channel c, unsigned long off, int n, const void* b) {
    if (int r = io(c).dev->write(off, b, n)) { io(c).error = r; return EXT2_ET_SHORT_WRITE; }
    return 0;
}
errcode_t ioFlush(io_channel c) {
    if (int r = io(c).dev->flush()) { io(c).error = r; return EXT2_ET_SHORT_WRITE; }
    return 0;
}
errcode_t ioZero(io_channel c, unsigned long long blk, unsigned long long count) {
    static const std::vector<uint8_t> zero(1 << 20);
    uint64_t off = blk * c->block_size, left = count * c->block_size;
    while (left) {
        const size_t n = std::min<uint64_t>(left, zero.size());
        if (int r = io(c).dev->write(off, zero.data(), n)) { io(c).error = r; return EXT2_ET_SHORT_WRITE; }
        off += n; left -= n;
    }
    return 0;
}

io_manager manager() {
    gManager.magic = EXT2_ET_MAGIC_IO_MANAGER;
    gManager.name = "drive";
    gManager.open = ioOpen;
    gManager.close = ioClose;
    gManager.set_blksize = ioBlockSize;
    gManager.read_blk = ioRead32;
    gManager.write_blk = ioWrite32;
    gManager.read_blk64 = ioRead;
    gManager.write_blk64 = ioWrite;
    gManager.write_byte = ioWriteByte;
    gManager.flush = ioFlush;
    gManager.zeroout = ioZero;
    return &gManager;
}

using Inode = ext2_inode_large;
ext2_inode* small(Inode& i) { return reinterpret_cast<ext2_inode*>(&i); }

class ExtFileSystem : public FileSystem {
public:
    ~ExtFileSystem() override { if (fs_) ext2fs_free(fs_); }

    int mount(CachedDevice& dev, bool ro) {
        io_.dev = &dev;
        gOpening = &io_;
        ro = ro || dev.readOnly();
        const int flags = EXT2_FLAG_64BITS;
        errcode_t e = 0;
        if (!ro) {
            e = ext2fs_open2("drive", nullptr, flags | EXT2_FLAG_RW, 0, 0, manager(), &fs_);
            if (e == EXT2_ET_RO_UNSUPP_FEATURE) { fs_ = nullptr; ro = true; note_ = NFS_NOTE_FEATURE; }
            else if (e) return fail(e);
        }
        if (fs_ && ext2fs_has_feature_journal_needs_recovery(fs_->super) && writable()) {
            // Finish what Linux had committed before the drive was unplugged.
            if (ext2fs_run_ext3_journal(&fs_)) { ro = true; note_ = NFS_NOTE_NEEDS_CHECK; }
            io_.dev->settle();
        }
        if (fs_ && !ro) {
            if (!writable()) { ro = true; note_ = NFS_NOTE_FEATURE; }
            else if (!(fs_->super->s_state & EXT2_VALID_FS) || (fs_->super->s_state & EXT2_ERROR_FS) ||
                     (ext2fs_has_feature_journal(fs_->super) && ext2fs_check_ext3_journal(fs_))) {
                ro = true;
                note_ = NFS_NOTE_NEEDS_CHECK;
            }
        }
        if (ro) {
            if (fs_) ext2fs_free(fs_);
            fs_ = nullptr;
            if ((e = ext2fs_open2("drive", nullptr, flags, 0, 0, manager(), &fs_))) return fail(e);
        }
        ro_ = ro;
        // Backup superblocks are left alone, as the Linux driver does.
        fs_->flags |= EXT2_FLAG_MASTER_SB_ONLY;
        // Linux updates the superblock's totals lazily; the groups' own counts are the exact ones.
        if (!ext2fs_has_feature_bigalloc(fs_->super)) {
            uint64_t blocks = 0;
            uint32_t inodes = 0;
            for (dgrp_t g = 0; g < fs_->group_desc_count; g++) {
                blocks += ext2fs_bg_free_blocks_count(fs_, g);
                inodes += ext2fs_bg_free_inodes_count(fs_, g);
            }
            const bool stale = blocks != ext2fs_free_blocks_count(fs_->super) || inodes != fs_->super->s_free_inodes_count;
            ext2fs_free_blocks_count_set(fs_->super, blocks);
            fs_->super->s_free_inodes_count = inodes;
            if (stale && !ro) {
                ext2fs_mark_super_dirty(fs_);
                if ((e = ext2fs_flush2(fs_, 0))) return check(e);
            }
        }
        type_ = ext2fs_has_feature_extents(fs_->super) ? "ext4" : ext2fs_has_feature_journal(fs_->super) ? "ext3" : "ext2";
        label_.assign((const char*)fs_->super->s_volume_name, strnlen((const char*)fs_->super->s_volume_name, 16));
        generation_ = std::random_device{}();
        return 0;
    }

    const char* type() const override { return type_; }

    void info(nfs_info* out) override {
        *out = {};
        const uint64_t free = ext2fs_free_blocks_count(fs_->super), keep = margin();
        out->total = (uint64_t)ext2fs_blocks_count(fs_->super) * fs_->blocksize;
        out->free = free > keep ? (free - keep) * fs_->blocksize : 0;
        out->read_only = ro_;
        out->note = note_;
        out->label = label_.c_str();
    }

    int sync() override {
        if (ro_) return 0;
        if (!changing_) return io_.dev->flush();
        if (damaged_) return -EIO;  // stays marked "not clean"
        fs_->super->s_state |= EXT2_VALID_FS;
        ext2fs_mark_super_dirty(fs_);
        errcode_t e = ext2fs_set_gdt_csum(fs_);
        if (!e) e = flushAll();
        if (e) { fs_->super->s_state &= ~EXT2_VALID_FS; return check(e); }
        changing_ = false;
        synced_ = time(nullptr);
        return 0;
    }

    int unmount() override {
        const int r = sync();
        ext2fs_free(fs_);
        fs_ = nullptr;
        return r;
    }

    int list(const char* path, nfs_list_cb cb, void* ctx, bool) override {
        ext2_ino_t dir;
        Inode in;
        int r = lookup(path, &dir, &in);
        if (r) return r;
        if (!LINUX_S_ISDIR(in.i_mode)) return -ENOTDIR;
        if (in.i_flags & EXT4_ENCRYPT_FL) return -EOPNOTSUPP;
        std::vector<std::pair<std::string, ext2_ino_t>> names;
        errcode_t e = ext2fs_dir_iterate2(fs_, dir, 0, nullptr,
            [](ext2_ino_t, int, ext2_dir_entry* d, int, int, char*, void* p) {
                std::string n(d->name, ext2fs_dirent_name_len(d));
                if (d->inode && n != "." && n != "..")
                    static_cast<std::vector<std::pair<std::string, ext2_ino_t>>*>(p)->emplace_back(std::move(n), d->inode);
                return 0;
            }, &names);
        if (e) return check(e);
        for (auto& n : names) {
            nfs_stat st{};
            if (ext2fs_read_inode_full(fs_, n.second, small(in), sizeof in)) st.flags = NFS_UNSUPPORTED;
            else describe(n.second, in, &st);
            if (n.first[0] == '.') st.flags |= NFS_HIDDEN;
            if ((r = cb(ctx, n.first.c_str(), &st))) return r;
        }
        return 0;
    }

    int stat(const char* path, nfs_stat* out) override {
        ext2_ino_t ino;
        Inode in;
        *out = {};
        if (int r = lookup(path, &ino, &in)) return r;
        describe(ino, in, out);
        return 0;
    }

    int create(const char* path, bool directory) override {
        int r = begin(path);
        if (r) return r;
        std::string name;
        ext2_ino_t parent, ino;
        Inode dir, in;
        if ((r = locateParent(path, &parent, &dir, &name))) return r;
        if (!(r = lookup(path, &ino, &in))) return -EEXIST;
        if (r != -ENOENT) return r;
        if (!room(8)) return -ENOSPC;
        const uint32_t now = (uint32_t)time(nullptr);
        if (directory) {
            if ((r = check(ext2fs_mkdir2(fs_, parent, 0, 0, EXT2FS_LINK_EXPAND, name.c_str(), nullptr)))) return r;
            if ((r = lookup(path, &ino, &in))) return r;
            own(in, dir, LINUX_S_IFDIR | 0755 | (dir.i_mode & LINUX_S_ISGID), now);
            if ((r = check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in)))) return r;
            // The directory block's checksum covers i_generation, which has just been set.
            if (ext2fs_has_feature_metadata_csum(fs_->super) && !(in.i_flags & EXT4_INLINE_DATA_FL)) {
                char* block;
                blk64_t blk;
                if ((r = check(ext2fs_new_dir_block(fs_, ino, parent, &block)))) return r;
                errcode_t e = ext2fs_bmap2(fs_, ino, small(in), nullptr, 0, 0, nullptr, &blk);
                if (!e) e = ext2fs_write_dir_block4(fs_, blk, block, 0, ino);
                ext2fs_free_mem(&block);
                if (e) return check(e);
            }
        } else {
            if ((r = check(ext2fs_new_inode(fs_, parent, LINUX_S_IFREG | 0644, nullptr, &ino)))) return r;
            if ((r = check(ext2fs_link(fs_, parent, name.c_str(), ino, EXT2_FT_REG_FILE | EXT2FS_LINK_EXPAND)))) return r;
            in = {};
            in.i_links_count = 1;
            in.i_extra_isize = sizeof(Inode) - EXT2_GOOD_OLD_INODE_SIZE;
            own(in, dir, LINUX_S_IFREG | 0644, now);
            if (ext2fs_has_feature_extents(fs_->super)) {
                ext2_extent_handle_t h;  // opening it initialises an empty extent tree
                if ((r = check(ext2fs_extent_open2(fs_, ino, small(in), &h)))) return r;
                ext2fs_extent_free(h);
            }
            if ((r = check(ext2fs_write_new_inode(fs_, ino, small(in))))) return r;
            if ((r = check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in)))) return r;
            ext2fs_inode_alloc_stats2(fs_, ino, 1, 0);
        }
        return touch(parent);
    }

    int remove(const char* path) override {
        int r = begin(path);
        if (r) return r;
        ext2_ino_t ino, parent;
        Inode in, dir;
        std::string name;
        if ((r = lookup(path, &ino, &in)) || (r = locateParent(path, &parent, &dir, &name))) return r;
        if (in.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL)) return -EPERM;
        const bool isDir = LINUX_S_ISDIR(in.i_mode);
        if (isDir) {
            bool empty = true;
            errcode_t e = ext2fs_dir_iterate2(fs_, ino, 0, nullptr,
                [](ext2_ino_t, int, ext2_dir_entry* d, int, int, char*, void* p) {
                    const int n = ext2fs_dirent_name_len(d);
                    if (d->inode && !(n == 1 && d->name[0] == '.') && !(n == 2 && d->name[0] == '.' && d->name[1] == '.'))
                        *static_cast<bool*>(p) = false;
                    return 0;
                }, &empty);
            if (e) return check(e);
            if (!empty) return -ENOTEMPTY;
        }
        if ((r = check(ext2fs_unlink(fs_, parent, name.c_str(), 0, 0)))) return r;
        if ((r = release(ino, in, isDir))) return r;
        return touch(parent, isDir ? -1 : 0);
    }

    int rename(const char* from, const char* to) override {
        int r = begin(from);
        if (r || (r = begin(to))) return r;
        ext2_ino_t ino, other, fromDir, toDir;
        Inode in, tmp;
        std::string fromName, toName;
        if ((r = lookup(from, &ino, &in))) return r;
        if (!strcmp(from, to)) return 0;
        if ((r = locateParent(from, &fromDir, &tmp, &fromName)) || (r = locateParent(to, &toDir, &tmp, &toName))) return r;
        if (!(r = lookup(to, &other, &tmp))) return -EEXIST;
        if (r != -ENOENT) return r;
        if (in.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL)) return -EPERM;
        const bool isDir = LINUX_S_ISDIR(in.i_mode);
        if (isDir) for (std::string p = to; p.size() > 1;) {  // not into itself or anything beneath it
            const size_t s = p.rfind('/');
            p.resize(s ? s : 1);
            if (!lookup(p.c_str(), &other, &tmp) && other == ino) return -EINVAL;
        }
        if (!room(8)) return -ENOSPC;
        const int kind = isDir ? EXT2_FT_DIR : LINUX_S_ISREG(in.i_mode) ? EXT2_FT_REG_FILE : LINUX_S_ISLNK(in.i_mode) ? EXT2_FT_SYMLINK
                       : LINUX_S_ISCHR(in.i_mode) ? EXT2_FT_CHRDEV : LINUX_S_ISBLK(in.i_mode) ? EXT2_FT_BLKDEV
                       : LINUX_S_ISFIFO(in.i_mode) ? EXT2_FT_FIFO : LINUX_S_ISSOCK(in.i_mode) ? EXT2_FT_SOCK : EXT2_FT_UNKNOWN;
        if ((r = check(ext2fs_link(fs_, toDir, toName.c_str(), ino, kind | EXT2FS_LINK_EXPAND)))) return r;
        if (isDir && fromDir != toDir) {
            errcode_t e = ext2fs_dir_iterate2(fs_, ino, 0, nullptr,
                [](ext2_ino_t, int, ext2_dir_entry* d, int, int, char*, void* p) {
                    if (ext2fs_dirent_name_len(d) != 2 || d->name[0] != '.' || d->name[1] != '.') return 0;
                    d->inode = *static_cast<ext2_ino_t*>(p);
                    return DIRENT_CHANGED | DIRENT_ABORT;
                }, &toDir);
            if (e) return check(e);
        }
        if ((r = check(ext2fs_unlink(fs_, fromDir, fromName.c_str(), 0, 0)))) return r;
        const int links = isDir && fromDir != toDir ? 1 : 0;
        if ((r = touch(fromDir, -links)) || (r = touch(toDir, links))) return r;
        return touch(ino, 0, true);
    }

    int64_t read(uint64_t id, int64_t off, void* buf, int64_t len) override {
        if (off < 0 || len < 0) return -EINVAL;
        ext2_file_t f;
        if (int r = open(id, false, &f)) return r;
        int64_t done = 0;
        errcode_t e = ext2fs_file_llseek(f, off, EXT2_SEEK_SET, nullptr);
        while (!e && done < len) {
            unsigned got = 0;
            e = ext2fs_file_read(f, (char*)buf + done, (unsigned)std::min<int64_t>(len - done, 1 << 30), &got);
            if (!got) break;
            done += got;
        }
        const errcode_t c = ext2fs_file_close(f);
        if (e || c) return check(e ? e : c);
        return done;
    }

    int64_t write(uint64_t id, int64_t off, const void* buf, int64_t len) override {
        if (off < 0 || len < 0) return -EINVAL;
        int r = begin(nullptr);
        ext2_file_t f;
        if (r || (r = open(id, true, &f))) return r;
        ext2_inode* in = ext2fs_file_get_inode(f);
        const ext2_ino_t ino = (ext2_ino_t)id;
        const uint64_t bs = fs_->blocksize, first = (off + bs - 1) / bs, last = (off + len) / bs;
        errcode_t e = 0;
        if (!room(len / bs + 16)) r = -ENOSPC;
        // Allocate all whole blocks at once: contiguous on disk, and one metadata update
        // instead of one per block. They are overwritten straight away.
        else if (last > first && (in->i_flags & EXT4_EXTENTS_FL) && !(in->i_flags & EXT4_INLINE_DATA_FL))
            e = ext2fs_fallocate(fs_, EXT2_FALLOCATE_FORCE_INIT | EXT2_FALLOCATE_INIT_BEYOND_EOF, ino, in, ~0ULL, first, last - first);
        if (!r && !e) e = ext2fs_write_inode(fs_, ino, in);
        if (!r && !e) e = ext2fs_file_llseek(f, off, EXT2_SEEK_SET, nullptr);
        for (int64_t done = 0; !r && !e && done < len;) {
            unsigned put = 0;
            e = ext2fs_file_write(f, (const char*)buf + done, (unsigned)std::min<int64_t>(len - done, 1 << 30), &put);
            done += put;
        }
        const errcode_t c = ext2fs_file_close(f);
        if (r) return r;
        if (e || c) return check(e ? e : c);
        return (r = touch(ino)) ? r : len;
    }

    int truncate(uint64_t id, int64_t size) override {
        if (size < 0) return -EINVAL;
        int r = begin(nullptr);
        ext2_file_t f;
        if (r || (r = open(id, true, &f))) return r;
        if (!room(8)) { ext2fs_file_close(f); return -ENOSPC; }
        errcode_t e = ext2fs_file_set_size2(f, size);
        const errcode_t c = ext2fs_file_close(f);
        if (e || c) return check(e ? e : c);
        return touch((ext2_ino_t)id);
    }

    int reserve(uint64_t id, int64_t size) override {
        if (size < 0) return -EINVAL;
        if (ro_) return -EROFS;
        Inode in;
        if (int r = inode(id, &in)) return r;
        return room(size / fs_->blocksize + 16) ? 0 : -ENOSPC;
    }

    // A full sync writes every changed bitmap, so many small files in a row share one. The app
    // always calls sync() at the end.
    int finish(uint64_t) override { return time(nullptr) - synced_ < 2 ? 0 : sync(); }

private:
    bool writable() const {
        const ext2_super_block* s = fs_->super;
        return !ext2fs_has_feature_shared_blocks(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_quota(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_project(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_encrypt(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_casefold(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_verity(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_bigalloc(const_cast<ext2_super_block*>(s)) &&
               !ext2fs_has_feature_mmp(const_cast<ext2_super_block*>(s));
    }

    int fail(errcode_t e) {
        fs_ = nullptr;
        if (e == EXT2_ET_UNSUPP_FEATURE || e == EXT2_ET_RO_UNSUPP_FEATURE || e == EXT2_ET_REV_TOO_HIGH) return -ENOTSUP;
        return io_.error ? io_.error : -EIO;
    }

    // Turns a library error into an errno. Anything unexpected while changing the volume
    // stops all further changes, and it stays marked for fsck.
    int check(errcode_t e) {
        if (!e) return 0;
        switch (e) {
            case EXT2_ET_FILE_NOT_FOUND: return -ENOENT;
            case EXT2_ET_NO_DIRECTORY: return -ENOTDIR;
            case EXT2_ET_SYMLINK_LOOP: return -ELOOP;
            case EXT2_ET_FILE_EXISTS: return -EEXIST;
            case EXT2_ET_FILE_TOO_BIG: return -EFBIG;
            case EXT2_ET_BLOCK_ALLOC_FAIL: case EXT2_ET_INODE_ALLOC_FAIL: return -ENOSPC;
            case EXT2_ET_NO_MEMORY: return -ENOMEM;
            default: break;
        }
        if (changing_) damaged_ = true;
        const int r = io_.error;
        io_.error = 0;
        return r ? r : e > 0 && e < 134 ? -(int)e : -EIO;
    }

    // libext2fs misbehaves on a completely full volume; Linux also keeps a reserve for root.
    uint64_t margin() const {
        const uint64_t r = ext2fs_r_blocks_count(fs_->super);
        return r ? r : std::min<uint64_t>(ext2fs_blocks_count(fs_->super) / 50, 16384);
    }
    bool room(uint64_t blocks) const { return ext2fs_free_blocks_count(fs_->super) > margin() + blocks; }

    errcode_t flushAll() {
        io_.bitmaps = true;
        errcode_t e = ext2fs_write_bitmaps(fs_);
        io_.bitmaps = false;
        return e ? e : ext2fs_flush2(fs_, 0);
    }

    // Call before every change.
    int begin(const char* path) {
        if (ro_) return -EROFS;
        if (damaged_) return -EIO;
        if (path && (!strcmp(path, "/") || !strcmp(path, "/lost+found") || !strncmp(path, "/lost+found/", 12))) return -EPERM;
        if (!fs_->block_map || !fs_->inode_map) {  // slow on large disks, so only once needed
            io_.bitmaps = true;
            const errcode_t e = ext2fs_read_bitmaps(fs_);
            io_.bitmaps = false;
            if (e) return check(e);
        }
        if (changing_) return 0;
        changing_ = true;
        fs_->super->s_state &= ~EXT2_VALID_FS;
        ext2fs_mark_super_dirty(fs_);
        return check(flushAll());
    }

    int lookup(const char* path, ext2_ino_t* ino, Inode* in) {
        if (int r = check(ext2fs_namei(fs_, EXT2_ROOT_INO, EXT2_ROOT_INO, path, ino))) return r;
        return check(ext2fs_read_inode_full(fs_, *ino, small(*in), sizeof *in));
    }

    int locateParent(const char* path, ext2_ino_t* ino, Inode* in, std::string* name) {
        const char* slash = strrchr(path, '/');
        if (!slash || !slash[1]) return -EINVAL;
        *name = slash + 1;
        if (*name == "." || *name == "..") return -EINVAL;
        if (name->size() > EXT2_NAME_LEN) return -ENAMETOOLONG;
        const std::string dir(path, slash == path ? 1 : slash - path);
        if (int r = lookup(dir.c_str(), ino, in)) return r;
        if (!LINUX_S_ISDIR(in->i_mode)) return -ENOTDIR;
        return in->i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL) ? -EPERM : 0;
    }

    static uint64_t idOf(ext2_ino_t ino, const Inode& in) { return (uint64_t)in.i_generation << 32 | ino; }

    int inode(uint64_t id, Inode* in) {
        const ext2_ino_t ino = (ext2_ino_t)id;
        if (ino < EXT2_FIRST_INODE(fs_->super) || ino > fs_->super->s_inodes_count) return -EPERM;
        if (int r = check(ext2fs_read_inode_full(fs_, ino, small(*in), sizeof *in))) return r;
        if (!in->i_links_count || idOf(ino, *in) != id) return -ESTALE;
        if (LINUX_S_ISDIR(in->i_mode)) return -EISDIR;
        nfs_stat st{};
        describe(ino, *in, &st);
        return st.flags & (NFS_LINK | NFS_UNSUPPORTED) ? -EOPNOTSUPP : 0;
    }

    int open(uint64_t id, bool write, ext2_file_t* f) {
        Inode in;
        if (int r = inode(id, &in)) return r;
        if (write && (in.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL))) return -EPERM;
        return check(ext2fs_file_open(fs_, (ext2_ino_t)id, write ? EXT2_FILE_WRITE : 0, f));
    }

    static void describe(ext2_ino_t ino, const Inode& in, nfs_stat* st) {
        st->id = idOf(ino, in);
        const int64_t epoch = in.i_extra_isize >= 12 ? (int64_t)(in.i_mtime_extra & 3) << 32 : 0;
        st->mtime = (int32_t)in.i_mtime + epoch;
        if (LINUX_S_ISDIR(in.i_mode)) st->flags |= NFS_DIR;
        else if (LINUX_S_ISLNK(in.i_mode)) st->flags |= NFS_LINK;
        else if (LINUX_S_ISREG(in.i_mode)) st->size = EXT2_I_SIZE(&in);
        else st->flags |= NFS_UNSUPPORTED;
        if (in.i_flags & EXT4_ENCRYPT_FL) st->flags |= NFS_UNSUPPORTED;
        if (in.i_flags & EXT2_IMMUTABLE_FL) st->flags |= NFS_READONLY;
    }

    // New items belong to whoever owns the folder, so they stay editable on the Linux PC.
    void own(Inode& in, const Inode& dir, int mode, uint32_t now) {
        in.i_mode = mode;
        in.i_uid = dir.i_uid;
        in.i_gid = dir.i_gid;
        in.osd2.linux2.l_i_uid_high = dir.osd2.linux2.l_i_uid_high;
        in.osd2.linux2.l_i_gid_high = dir.osd2.linux2.l_i_gid_high;
        in.i_generation = generation_++;
        in.i_atime = in.i_ctime = in.i_mtime = now;
        if (EXT2_INODE_SIZE(fs_->super) > EXT2_GOOD_OLD_INODE_SIZE && in.i_extra_isize >= 24) {
            in.i_crtime = now;
            in.i_atime_extra = in.i_ctime_extra = in.i_mtime_extra = in.i_crtime_extra = 0;
        }
    }

    int touch(ext2_ino_t ino, int links = 0, bool changeOnly = false) {
        Inode in;
        if (int r = check(ext2fs_read_inode_full(fs_, ino, small(in), sizeof in))) return r;
        const uint32_t now = (uint32_t)time(nullptr);
        const bool extra = EXT2_INODE_SIZE(fs_->super) > EXT2_GOOD_OLD_INODE_SIZE && in.i_extra_isize >= 12;
        in.i_ctime = now;
        if (extra) in.i_ctime_extra = 0;
        if (!changeOnly) {
            in.i_mtime = now;
            if (extra) in.i_mtime_extra = 0;
        }
        // A count of 1 means "too many to count" on directories.
        if (links && in.i_links_count > 1) in.i_links_count += links;
        return check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in));
    }

    // Drops one name; frees the inode when it was the last.
    int release(ext2_ino_t ino, Inode& in, bool isDir) {
        in.i_ctime = (uint32_t)time(nullptr);
        if (!isDir && in.i_links_count > 1) {
            in.i_links_count--;
            return check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in));
        }
        int r;
        in.i_links_count = 0;
        ext2fs_set_dtime(fs_, small(in));
        if (ext2fs_has_feature_ea_inode(fs_->super)) {
            ext2_xattr_handle* h;
            if ((r = check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in)))) return r;
            if ((r = check(ext2fs_xattrs_open(fs_, ino, &h)))) return r;
            errcode_t e = ext2fs_xattrs_read(h);
            if (!e) e = ext2fs_xattr_remove_all(h);
            ext2fs_xattrs_close(&h);
            if (e) return check(e);
            if ((r = check(ext2fs_read_inode_full(fs_, ino, small(in), sizeof in)))) return r;
        }
        if ((r = check(ext2fs_free_ext_attr(fs_, ino, &in)))) return r;
        if (ext2fs_inode_has_valid_blocks2(fs_, small(in)) &&
            (r = check(ext2fs_punch(fs_, ino, small(in), nullptr, 0, ~0ULL)))) return r;
        ext2fs_inode_alloc_stats2(fs_, ino, -1, isDir);
        return check(ext2fs_write_inode_full(fs_, ino, small(in), sizeof in));
    }

    Io io_;
    ext2_filsys fs_ = nullptr;
    bool ro_ = false, changing_ = false, damaged_ = false;
    int note_ = 0;
    time_t synced_ = 0;
    uint32_t generation_ = 0;
    const char* type_ = "ext4";
    std::string label_;
};

}  // namespace

int mountExt(CachedDevice& dev, bool readOnly, std::unique_ptr<FileSystem>& out) {
    auto fs = std::make_unique<ExtFileSystem>();
    const int r = fs->mount(dev, readOnly);
    if (!r) out = std::move(fs);
    return r;
}
