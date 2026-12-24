// What the host's driver made of shaders, kept on disk for the next start:
// gpu_cache.c.
#pragma once
#include "b580.h"

/** What's there under a name of 32 bytes: made by malloc(), n bytes. NULL: nothing, or nothing that's as it was written. Any thread may ask. */
void *gpu_cache_get(const u8 name[32], u64 *n);
void gpu_cache_put(const u8 name[32], const void *data, u64 n);
/** For tests: how much there may be, in bytes; and it's looked for anew where it is. */
void gpu_cache_anew(u64 most);
