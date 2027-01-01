cmake_minimum_required(VERSION 3.22)
project(nvmefs C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(TP ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)
if(NOT EXISTS ${TP}/ntfs-3g)  # a fresh download has the libraries in one archive
    file(ARCHIVE_EXTRACT INPUT ${TP}.zip DESTINATION ${TP}/..)
endif()

file(GLOB NTFS_SRC ${TP}/ntfs-3g/libntfs-3g/*.c)
list(FILTER NTFS_SRC EXCLUDE REGEX "/(unix_io|win32_io)\\.c$")
add_library(ntfs3g STATIC ${NTFS_SRC})
target_include_directories(ntfs3g PUBLIC config/ntfs ${TP}/ntfs-3g/include/ntfs-3g)
target_compile_definitions(ntfs3g PUBLIC HAVE_CONFIG_H _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(ntfs3g PRIVATE -O2 -fno-strict-aliasing -w)

# ff.h finds ffconf.h next to itself first, so build from a copy that sits beside our settings.
set(FF ${CMAKE_CURRENT_BINARY_DIR}/fatfs)
foreach(f ff.c ff.h ffunicode.c diskio.h)
    configure_file(${TP}/fatfs/source/${f} ${FF}/${f} COPYONLY)
endforeach()
configure_file(config/fatfs/ffconf.h ${FF}/ffconf.h COPYONLY)
add_library(fatfs STATIC ${FF}/ff.c ${FF}/ffunicode.c)
target_include_directories(fatfs PUBLIC ${FF})
target_compile_options(fatfs PRIVATE -O2 -w)

set(E2 ${TP}/e2fsprogs)
set(E2_SRC alloc alloc_sb alloc_stats alloc_tables atexit badblocks bb_inode bitmaps bitops blkmap64_ba
    blkmap64_rb blknum block bmap check_desc closefs crc16 crc32c csum dblist dblist_dir dirblock dirhash
    dir_iterate expanddir ext_attr extent fallocate fileio freefs gen_bitmap gen_bitmap64 get_num_dirs
    hashmap i_block icount ind_block initialize inline inline_data inode io_manager link lookup mkdir mkjournal
    mmp namei native newdir nls_utf8 openfs progress punch rbtree read_bb rw_bitmaps sha256 sha512 swapfs
    symlink unlink valid_blk version)
list(TRANSFORM E2_SRC PREPEND ${E2}/lib/ext2fs/)
list(TRANSFORM E2_SRC APPEND .c)
add_library(ext2fs STATIC ${E2_SRC} config/ext2/ext2fs/ext2_err.c config/ext2/stubs.c ${E2}/lib/et/error_message.c
    ${E2}/lib/et/et_name.c ${E2}/lib/et/init_et.c ${E2}/lib/et/com_err.c ${E2}/lib/et/com_right.c
    ${E2}/debugfs/journal.c ${E2}/e2fsck/recovery.c ${E2}/e2fsck/revoke.c)
target_include_directories(ext2fs PUBLIC config/ext2 config/ext2/ext2fs ${E2}/lib
    PRIVATE ${E2}/lib/ext2fs ${E2}/lib/et ${E2}/e2fsck ${E2}/debugfs)
target_compile_definitions(ext2fs PRIVATE HAVE_CONFIG_H DEBUGFS _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(ext2fs PRIVATE -O2 -fno-strict-aliasing -w)

set(MB ${TP}/mbedtls/library)
add_library(mbedcrypto STATIC ${MB}/aes.c ${MB}/aesce.c ${MB}/aesni.c ${MB}/block_cipher.c ${MB}/ccm.c
    ${MB}/constant_time.c ${MB}/platform_util.c ${MB}/sha256.c)
target_include_directories(mbedcrypto PUBLIC ${TP}/mbedtls/include config)
target_compile_definitions(mbedcrypto PUBLIC MBEDTLS_CONFIG_FILE="bitlocker_crypto_config.h")
target_compile_options(mbedcrypto PRIVATE -O3)

# Each library has its own config.h, so each wrapper sees only its own library.
add_library(fs_ntfs OBJECT src/ntfs_fs.c)
target_link_libraries(fs_ntfs PRIVATE ntfs3g)
add_library(fs_fat OBJECT src/fat_fs.cpp)
target_link_libraries(fs_fat PRIVATE fatfs)
add_library(fs_ext OBJECT src/ext_fs.cpp)
target_link_libraries(fs_ext PRIVATE ext2fs)
add_library(nvmecore STATIC src/cached_device.cpp src/scsi_disk.cpp src/usbfs.cpp src/partitions.cpp src/bitlocker.cpp
    src/fs.cpp $<TARGET_OBJECTS:fs_ntfs> $<TARGET_OBJECTS:fs_fat> $<TARGET_OBJECTS:fs_ext>)
target_include_directories(nvmecore PUBLIC src)
target_link_libraries(nvmecore PUBLIC mbedcrypto PRIVATE ntfs3g fatfs ext2fs)
foreach(t nvmecore fs_ntfs fs_fat fs_ext)
    target_compile_options(${t} PRIVATE -O2 -Wall -Wextra)
endforeach()

if(ANDROID AND NOT HOST_TOOLS)
    add_library(nvmefs SHARED src/jni.cpp)
    target_link_libraries(nvmefs PRIVATE nvmecore log)
    target_compile_definitions(nvmefs PRIVATE $<$<CONFIG:Debug>:IMAGE_VIEWER>)
    target_link_options(nvmefs PRIVATE -Wl,-z,max-page-size=16384)
else()
    add_executable(fstool tests/fstool.cpp)
    target_link_libraries(fstool PRIVATE nvmecore)
    add_executable(scsitest tests/scsitest.cpp)
    target_link_libraries(scsitest PRIVATE nvmecore)
    # Runs inside the virtual machines that tests/usb.sh starts
    add_executable(usbtest tests/usbtest.cpp)
    target_link_libraries(usbtest PRIVATE nvmecore -static)
endif()
