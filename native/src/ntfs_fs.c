#include "ntfs_fs.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/fs.h>
#include "config.h"
#include "types.h"
#include "attrib.h"
#include "device.h"
#include "dir.h"
#include "inode.h"
#include "layout.h"
#include "logging.h"
#include "misc.h"
#include "ntfstime.h"
#include "unistr.h"
#include "volume.h"

struct nfs_volume {
    nfs_device dev;
    s64 pos;
    ntfs_volume* vol;
    int hibernated;
};

static int err_or(int fallback) { return errno ? -errno : -fallback; }

/* ---- device glue ---- */
#define SELF(d) ((nfs_volume*)(d)->d_private)

static int dev_open(struct ntfs_device* d, int flags) {
    if ((flags & O_ACCMODE) != O_RDONLY && SELF(d)->dev.read_only) { errno = EROFS; return -1; }
    NDevSetBlock(d);
    if ((flags & O_ACCMODE) == O_RDONLY) NDevSetReadOnly(d);
    NDevSetOpen(d);
    return 0;
}
static int dev_sync(struct ntfs_device* d) {
    if (NDevReadOnly(d)) return 0;
    int r = SELF(d)->dev.flush(SELF(d)->dev.ctx);
    if (r) { errno = -r; return -1; }
    NDevClearDirty(d);
    return 0;
}
static int dev_close(struct ntfs_device* d) {
    int r = NDevDirty(d) ? dev_sync(d) : 0;
    NDevClearOpen(d);
    return r;
}
static s64 dev_pread(struct ntfs_device* d, void* buf, s64 count, s64 off) {
    nfs_volume* v = SELF(d);
    if (off < 0 || count < 0) { errno = EINVAL; return -1; }
    if ((u64)off >= v->dev.size) return 0;
    if ((u64)count > v->dev.size - off) count = v->dev.size - off;
    if (count > 0x40000000) count = 0x40000000;
    int r = v->dev.read(v->dev.ctx, off, buf, (uint32_t)count);
    if (r) { errno = -r; return -1; }
    return count;
}
static s64 dev_pwrite(struct ntfs_device* d, const void* buf, s64 count, s64 off) {
    nfs_volume* v = SELF(d);
    if (NDevReadOnly(d)) { errno = EROFS; return -1; }
    if (off < 0 || count < 0 || (u64)off + count > v->dev.size) { errno = EINVAL; return -1; }
    if (count > 0x40000000) count = 0x40000000;
    NDevSetDirty(d);
    int r = v->dev.write(v->dev.ctx, off, buf, (uint32_t)count);
    if (r) { errno = -r; return -1; }
    return count;
}
static s64 dev_seek(struct ntfs_device* d, s64 off, int whence) {
    nfs_volume* v = SELF(d);
    s64 p = whence == SEEK_SET ? off : whence == SEEK_CUR ? v->pos + off : (s64)v->dev.size + off;
    if (p < 0) { errno = EINVAL; return -1; }
    return v->pos = p;
}
static s64 dev_read(struct ntfs_device* d, void* buf, s64 count) {
    s64 n = dev_pread(d, buf, count, SELF(d)->pos);
    if (n > 0) SELF(d)->pos += n;
    return n;
}
static s64 dev_write(struct ntfs_device* d, const void* buf, s64 count) {
    s64 n = dev_pwrite(d, buf, count, SELF(d)->pos);
    if (n > 0) SELF(d)->pos += n;
    return n;
}
static int dev_stat(struct ntfs_device* d, struct stat* st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFBLK | 0600;
    st->st_size = SELF(d)->dev.size;
    return 0;
}
static int dev_ioctl(struct ntfs_device* d, unsigned long req, void* arg) {
    switch (req) {
        case BLKGETSIZE64: *(u64*)arg = SELF(d)->dev.size; return 0;
        case BLKSSZGET: *(int*)arg = SELF(d)->dev.sector_size; return 0;
        case BLKBSZSET: return 0;
        default: errno = EOPNOTSUPP; return -1;
    }
}
static struct ntfs_device_operations dev_ops = {
    .open = dev_open, .close = dev_close, .seek = dev_seek, .read = dev_read, .write = dev_write,
    .pread = dev_pread, .pwrite = dev_pwrite, .sync = dev_sync, .stat = dev_stat, .ioctl = dev_ioctl,
};

/* ---- volume ---- */
static ntfs_volume* try_mount(nfs_volume* v, ntfs_mount_flags flags) {
    struct ntfs_device* d = ntfs_device_alloc("usb", 0, &dev_ops, v);
    if (!d) return NULL;
    v->pos = 0;
    errno = 0;
    ntfs_volume* vol = ntfs_device_mount(d, flags);
    if (!vol) {
        int e = errno;
        ntfs_device_free(d);
        errno = e;
    }
    return vol;
}

int nfs_mount(const nfs_device* dev, int read_only, nfs_volume** out) {
    ntfs_log_set_handler(ntfs_log_handler_null);
    ntfs_set_char_encoding(NULL); /* UTF-8 */
    nfs_volume* v = calloc(1, sizeof *v);
    if (!v) return -ENOMEM;
    v->dev = *dev;
    if (!read_only && !dev->read_only) {
        /* RECOVER replays nothing: it clears the journal after an unsafe unplug, as Linux does.
           A hibernated Windows is never overridden; that would corrupt its saved state. */
        v->vol = try_mount(v, NTFS_MNT_RECOVER);
        if (!v->vol && errno != EPERM) { int r = err_or(EIO); free(v); return r; }
        v->hibernated = !v->vol;
    }
    if (!v->vol) v->vol = try_mount(v, NTFS_MNT_RDONLY);
    if (!v->vol) { int r = err_or(EIO); free(v); return r; }
    /* Windows treats A.txt and a.txt as the same file; so must every lookup here. */
    if (ntfs_set_shown_files(v->vol, TRUE, TRUE, FALSE) || ntfs_set_ignore_case(v->vol) ||
        ntfs_volume_get_free_space(v->vol)) {
        int r = err_or(EIO);
        ntfs_umount(v->vol, FALSE);
        free(v);
        return r;
    }
    *out = v;
    return 0;
}

int nfs_unmount(nfs_volume* v) {
    errno = 0;
    int r = ntfs_umount(v->vol, FALSE) ? err_or(EIO) : 0;
    free(v);
    return r;
}

int nfs_sync(nfs_volume* v) {
    int r = 0;
    errno = 0;
    if (NVolReadOnly(v->vol)) return 0;
    if (ntfs_inode_sync(v->vol->lcnbmp_ni) || ntfs_inode_sync(v->vol->mft_ni)) r = err_or(EIO);
    if (ntfs_device_sync(v->vol->dev) && !r) r = err_or(EIO);
    return r;
}

void nfs_get_info(nfs_volume* v, nfs_info* out) {
    out->total = (u64)v->vol->nr_clusters << v->vol->cluster_size_bits;
    out->free = (u64)v->vol->free_clusters << v->vol->cluster_size_bits;
    out->read_only = NVolReadOnly(v->vol) ? 1 : 0;
    out->note = v->hibernated ? NFS_NOTE_HIBERNATED : 0;
    out->label = v->vol->vol_name ? v->vol->vol_name : "";
}

/* ---- inode helpers ---- */
static int is_dir(ntfs_inode* ni) { return (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0; }

static uint32_t flags_of(ntfs_inode* ni) {
    uint32_t f = is_dir(ni) ? NFS_DIR : 0;
    if (ni->flags & FILE_ATTR_HIDDEN) f |= NFS_HIDDEN;
    if (ni->flags & FILE_ATTR_SYSTEM) f |= NFS_SYSTEM;
    if (ni->flags & FILE_ATTR_READONLY) f |= NFS_READONLY;
    if (!is_dir(ni) && (ni->flags & FILE_ATTR_ENCRYPTED)) f |= NFS_UNSUPPORTED;
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        s64 n = 0;
        REPARSE_POINT* rp = ntfs_attr_readall(ni, AT_REPARSE_POINT, NULL, 0, &n);
        if (!rp || n < 8) {
            f |= NFS_UNSUPPORTED;
        } else if (rp->reparse_tag == IO_REPARSE_TAG_MOUNT_POINT || rp->reparse_tag == IO_REPARSE_TAG_SYMLINK) {
            f |= NFS_LINK;
        } else if ((rp->reparse_tag & const_cpu_to_le32(0xFFFF0FFF)) == IO_REPARSE_TAG_CLOUD) {
            /* OneDrive: offline / recall-on-access means the data is not on this disk */
            if (ni->flags & const_cpu_to_le32(0x00001000 | 0x00040000 | 0x00400000)) f |= NFS_UNSUPPORTED;
        } else {
            f |= NFS_UNSUPPORTED;
        }
        free(rp);
    }
    return f;
}

static void fill_stat(ntfs_inode* ni, nfs_stat* st) {
    st->id = MK_MREF(ni->mft_no, le16_to_cpu(ni->mrec->sequence_number));
    st->flags = flags_of(ni);
    st->size = st->flags & NFS_DIR ? 0 : ni->data_size;
    st->mtime = ntfs2timespec(ni->last_data_change_time).tv_sec;
}

/* Names Windows or BitLocker owns; altering them can make the volume unusable. */
static int is_protected(const char* path) {
    static const char* const names[] = {"/System Volume Information", "/$Extend"};
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(names[i]);
        if (!strncasecmp(path, names[i], n) && (!path[n] || path[n] == '/')) return 1;
    }
    return 0;
}

static ntfs_inode* open_path(nfs_volume* v, const char* path) {
    errno = 0;
    if (!strcmp(path, "/")) return ntfs_inode_open(v->vol, FILE_root);
    ntfs_inode* ni = ntfs_pathname_to_inode(v->vol, NULL, path);
    if (ni && ni->mft_no < FILE_first_user && ni->mft_no != FILE_root) {
        ntfs_inode_close(ni);
        errno = EPERM;
        return NULL;
    }
    return ni;
}

/* Splits "/a/b" into an open parent directory and the UTF-16 name "b". */
static int open_parent(nfs_volume* v, const char* path, ntfs_inode** dir, ntfschar** name, int* len) {
    const char* slash = strrchr(path, '/');
    *dir = NULL;
    *name = NULL;
    if (!slash || !slash[1]) return -EINVAL;
    char* parent = strndup(path, slash == path ? 1 : (size_t)(slash - path));
    if (!parent) return -ENOMEM;
    *dir = open_path(v, parent);
    int r = *dir ? 0 : err_or(ENOENT);
    free(parent);
    if (r) return r;
    if (!is_dir(*dir)) r = -ENOTDIR;
    else if ((*dir)->flags & FILE_ATTR_REPARSE_POINT) r = -EOPNOTSUPP;
    else if ((*len = ntfs_mbstoucs(slash + 1, name)) < 0) r = err_or(EINVAL);
    else if (*len < 1 || *len > 255) r = -ENAMETOOLONG;
    if (r) {
        ntfs_inode_close(*dir);
        *dir = NULL;
        free(*name);
        *name = NULL;
    }
    return r;
}

static int writable(nfs_volume* v, const char* path) {
    if (NVolReadOnly(v->vol)) return -EROFS;
    return path && is_protected(path) ? -EPERM : 0;
}

/* ---- directory operations ---- */
struct item { char* name; MFT_REF ref; };
struct items { struct item* v; size_t n, cap; int err; };

static int collect(void* ctx, const ntfschar* name, const int len, const int type, const s64 pos,
                   const MFT_REF ref, const unsigned dt) {
    struct items* l = ctx;
    (void)pos; (void)dt;
    if (type == FILE_NAME_DOS || MREF(ref) < FILE_first_user) return 0;
    char* s = NULL;
    if (ntfs_ucstombs(name, len, &s, 0) < 0) return 0;
    if (!strcmp(s, ".") || !strcmp(s, "..")) { free(s); return 0; }
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        struct item* p = realloc(l->v, cap * sizeof *p);
        if (!p) { free(s); l->err = ENOMEM; errno = ENOMEM; return -1; }
        l->v = p;
        l->cap = cap;
    }
    l->v[l->n].name = s;
    l->v[l->n++].ref = ref;
    return 0;
}

int nfs_list(nfs_volume* v, const char* path, nfs_list_cb cb, void* ctx) {
    ntfs_inode* dir = open_path(v, path);
    if (!dir) return err_or(ENOENT);
    struct items l = {0};
    int r = 0;
    s64 pos = 0;
    if (!is_dir(dir)) r = -ENOTDIR;
    else {
        /* In ignore-case mode readdir would hand back lower-cased names. */
        NVolSetCaseSensitive(v->vol);
        errno = 0;
        if (ntfs_readdir(dir, &pos, &l, collect)) r = l.err ? -l.err : err_or(EIO);
        NVolClearCaseSensitive(v->vol);
    }
    ntfs_inode_close(dir);
    for (size_t i = 0; i < l.n; i++) {
        if (!r) {
            nfs_stat st = {0};
            ntfs_inode* ni = ntfs_inode_open(v->vol, l.v[i].ref);
            if (ni) {
                fill_stat(ni, &st);
                ntfs_inode_close(ni);
            } else {
                st.flags = NFS_UNSUPPORTED; /* damaged entry: show it, allow nothing */
            }
            r = cb(ctx, l.v[i].name, &st);
        }
        free(l.v[i].name);
    }
    free(l.v);
    return r;
}

int nfs_stat_path(nfs_volume* v, const char* path, nfs_stat* out) {
    ntfs_inode* ni = open_path(v, path);
    if (!ni) return err_or(ENOENT);
    fill_stat(ni, out);
    return ntfs_inode_close(ni) ? err_or(EIO) : 0;
}

static int exists(nfs_volume* v, const char* path, u64* mft_no) {
    ntfs_inode* ni = ntfs_pathname_to_inode(v->vol, NULL, path);
    if (!ni) return 0;
    if (mft_no) *mft_no = ni->mft_no;
    ntfs_inode_close(ni);
    return 1;
}

int nfs_create(nfs_volume* v, const char* path, int directory) {
    int r = writable(v, path);
    if (r) return r;
    if (exists(v, path, NULL)) return -EEXIST;
    ntfs_inode* dir;
    ntfschar* name;
    int len;
    if ((r = open_parent(v, path, &dir, &name, &len))) return r;
    errno = 0;
    if (ntfs_forbidden_names(v->vol, name, len, TRUE)) {
        r = -EINVAL;
    } else {
        ntfs_inode* ni = ntfs_create(dir, const_cpu_to_le32(0), name, len, directory ? S_IFDIR : S_IFREG);
        if (!ni) {
            r = err_or(EIO);
        } else {
            if (!directory) ni->flags |= FILE_ATTR_ARCHIVE;
            NInoFileNameSetDirty(ni);
            NInoSetDirty(ni);
            if (ntfs_inode_close_in_dir(ni, dir)) r = err_or(EIO);
            ntfs_inode_update_times(dir, NTFS_UPDATE_MCTIME);
        }
    }
    if (ntfs_inode_close(dir) && !r) r = err_or(EIO);
    free(name);
    return r;
}

static int unlink_path(nfs_volume* v, const char* path) {
    ntfs_inode *dir, *ni;
    ntfschar* name;
    int len, r;
    if (!(ni = open_path(v, path))) return err_or(ENOENT);
    if (ni->mft_no < FILE_first_user) { ntfs_inode_close(ni); return -EPERM; }
    if ((r = open_parent(v, path, &dir, &name, &len))) { ntfs_inode_close(ni); return r; }
    errno = 0;
    if (ntfs_delete(v->vol, path, ni, dir, name, len)) r = err_or(EIO); /* closes both inodes */
    free(name);
    return r;
}

int nfs_delete(nfs_volume* v, const char* path) {
    int r = writable(v, path);
    return r ? r : unlink_path(v, path);
}

static int link_path(nfs_volume* v, const char* from, const char* to) {
    ntfs_inode *dir, *ni;
    ntfschar* name;
    int len, r;
    if (!(ni = open_path(v, from))) return err_or(ENOENT);
    if ((r = open_parent(v, to, &dir, &name, &len))) { ntfs_inode_close(ni); return r; }
    errno = 0;
    if (ntfs_forbidden_names(v->vol, name, len, TRUE)) r = -EINVAL;
    else if (ntfs_link(ni, dir, name, len)) r = err_or(EIO);
    else ntfs_inode_update_times(dir, NTFS_UPDATE_MCTIME);
    /* The directory must be closed first: syncing the file updates its new index entry. */
    if (ntfs_inode_close(dir) && !r) r = err_or(EIO);
    if (ntfs_inode_close(ni) && !r) r = err_or(EIO);
    free(name);
    return r;
}

static int move_path(nfs_volume* v, const char* from, const char* to) {
    int r = link_path(v, from, to);
    if (r) return r;
    if ((r = unlink_path(v, from))) unlink_path(v, to);
    return r;
}

int nfs_rename(nfs_volume* v, const char* from, const char* to) {
    int r = writable(v, from);
    if (r || (r = writable(v, to))) return r;
    if (!strcmp(from, to)) return 0;
    u64 src, other;
    if (!exists(v, from, &src)) return -ENOENT;
    if (src < FILE_first_user) return -EPERM;

    /* A folder must not be moved into itself or anything beneath it. */
    char* p = strdup(to);
    if (!p) return -ENOMEM;
    for (char* s = strrchr(p, '/'); s && s != p; s = strrchr(p, '/')) {
        *s = 0;
        if (exists(v, p, &other) && other == src) { free(p); return -EINVAL; }
    }
    free(p);

    if (exists(v, to, &other)) {
        if (other != src || strcasecmp(from, to)) return -EEXIST;
        /* Same name, different letter case: go through a temporary name. */
        size_t n = strlen(from) + 16;
        char* tmp = malloc(n);
        if (!tmp) return -ENOMEM;
        snprintf(tmp, n, "%s.~ren", from);
        if (exists(v, tmp, NULL)) r = -EEXIST;
        else if (!(r = move_path(v, from, tmp)) && (r = move_path(v, tmp, to))) move_path(v, tmp, from);
        free(tmp);
        return r;
    }
    return move_path(v, from, to);
}

/* ---- file contents ---- */
static int open_data(nfs_volume* v, uint64_t id, int write, ntfs_inode** ni, ntfs_attr** na) {
    if (write && NVolReadOnly(v->vol)) return -EROFS;
    if (MREF(id) < FILE_first_user) return -EPERM;
    errno = 0;
    if (!(*ni = ntfs_inode_open(v->vol, id))) return err_or(ENOENT);
    int r = 0;
    /* A reused record means the file we were given has since been deleted. */
    if (MSEQNO(id) != le16_to_cpu((*ni)->mrec->sequence_number)) r = -ESTALE;
    else if (is_dir(*ni)) r = -EISDIR;
    else if (flags_of(*ni) & (NFS_UNSUPPORTED | NFS_LINK)) r = -EOPNOTSUPP;
    else if (!(*na = ntfs_attr_open(*ni, AT_DATA, AT_UNNAMED, 0))) r = err_or(EIO);
    if (r) ntfs_inode_close(*ni);
    return r;
}

static int close_data(ntfs_inode* ni, ntfs_attr* na, int r) {
    ntfs_attr_close(na);
    errno = 0;
    if (ntfs_inode_close(ni) && !r) r = err_or(EIO);
    return r;
}

static void touch(ntfs_inode* ni) {
    ni->flags |= FILE_ATTR_ARCHIVE;
    NInoFileNameSetDirty(ni);
    ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
}

int64_t nfs_read(nfs_volume* v, uint64_t id, int64_t off, void* buf, int64_t len) {
    ntfs_inode* ni;
    ntfs_attr* na;
    if (off < 0 || len < 0) return -EINVAL;
    int r = open_data(v, id, 0, &ni, &na);
    if (r) return r;
    s64 done = 0;
    if (off >= na->data_size) len = 0;
    else if (len > na->data_size - off) len = na->data_size - off;
    while (done < len) {
        errno = 0;
        s64 n = ntfs_attr_pread(na, off + done, len - done, (char*)buf + done);
        if (n <= 0) { r = err_or(EIO); break; }
        done += n;
    }
    r = close_data(ni, na, r);
    return r ? r : done;
}

int64_t nfs_write(nfs_volume* v, uint64_t id, int64_t off, const void* buf, int64_t len) {
    ntfs_inode* ni;
    ntfs_attr* na;
    if (off < 0 || len < 0) return -EINVAL;
    int r = open_data(v, id, 1, &ni, &na);
    if (r) return r;
    s64 done = 0;
    while (done < len) {
        errno = 0;
        s64 n = ntfs_attr_pwrite(na, off + done, len - done, (const char*)buf + done);
        if (n <= 0) { r = err_or(EIO); break; }
        done += n;
    }
    if (done) touch(ni);
    r = close_data(ni, na, r);
    return r ? r : done;
}

static int resize(nfs_volume* v, uint64_t id, int64_t size, int solid) {
    ntfs_inode* ni;
    ntfs_attr* na;
    if (size < 0) return -EINVAL;
    int r = open_data(v, id, 1, &ni, &na);
    if (r) return r;
    errno = 0;
    if ((na->data_flags & ATTR_COMPRESSION_MASK) && size > na->initialized_size) {
        char zero = 0;
        if (!solid && ntfs_attr_pwrite(na, size - 1, 1, &zero) != 1) r = err_or(EIO);
    } else if (solid ? ntfs_attr_truncate_solid(na, size) : ntfs_attr_truncate(na, size)) {
        r = err_or(EIO);
    }
    if (!r) touch(ni);
    return close_data(ni, na, r);
}

int nfs_truncate(nfs_volume* v, uint64_t id, int64_t size) { return resize(v, id, size, 0); }
int nfs_reserve(nfs_volume* v, uint64_t id, int64_t size) { return resize(v, id, size, 1); }

int nfs_finish(nfs_volume* v, uint64_t id) {
    ntfs_inode* ni;
    ntfs_attr* na;
    int r = open_data(v, id, 1, &ni, &na);
    if (r) return r == -ENOENT || r == -ESTALE ? 0 : r; /* deleted while open */
    if (na->data_flags & ATTR_COMPRESSION_MASK) {
        errno = 0;
        if (ntfs_attr_pclose(na)) r = err_or(EIO);
    }
    r = close_data(ni, na, r);
    int s = nfs_sync(v);
    return r ? r : s;
}
