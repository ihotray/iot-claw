#ifndef CLAW_FS_UTIL_H
#define CLAW_FS_UTIL_H

#include <stddef.h>

int fs_sync_parent(const char *path);
int fs_mkdir_p(const char *path);
int fs_sha256_hex(const char *data, char *out, size_t out_cap);

#endif
