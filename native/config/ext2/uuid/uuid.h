// The two libuuid calls the journal code needs.
#pragma once
#include <stdio.h>
#include <string.h>
typedef unsigned char uuid_t[16];
static inline int uuid_is_null(const unsigned char* u) {
    static const unsigned char zero[16];
    return !memcmp(u, zero, 16);
}
static inline void uuid_unparse(const unsigned char* u, char* out) {
    for (int i = 0; i < 16; i++)
        out += sprintf(out, i == 4 || i == 6 || i == 8 || i == 10 ? "-%02x" : "%02x", u[i]);
}
