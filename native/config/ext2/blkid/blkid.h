// Journals on a second device are not supported, so looking one up always fails.
#pragma once
#include <stddef.h>
#include <sys/types.h>
typedef void* blkid_cache;
static inline int blkid_get_cache(blkid_cache* c, const char* f) { (void)f; *c = NULL; return 0; }
static inline void blkid_put_cache(blkid_cache c) { (void)c; }
static inline char* blkid_get_devname(blkid_cache c, const char* t, const char* v) { (void)c; (void)t; (void)v; return NULL; }
static inline char* blkid_devno_to_devname(dev_t d) { (void)d; return NULL; }
