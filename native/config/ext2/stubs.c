// Parts of libext2fs that deal with real devices and the environment, which the app never uses.
#include "ext2_fs.h"
#include "ext2fs.h"

io_manager unix_io_manager = 0;  // journals on a second device are not supported

char* ext2fs_safe_getenv(const char* name) { (void)name; return 0; }

errcode_t ext2fs_check_mount_point(const char* device, int* flags, char* mtpt, int len) {
    (void)device; (void)mtpt; (void)len;
    *flags = 0;
    return 0;
}
