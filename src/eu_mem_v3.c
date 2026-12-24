// The same for x86-64 CPUs with AVX2 (x86-64-v3): only called where they are.
#ifdef __x86_64__
#include "eu_mem.h"
#include <immintrin.h>
#include <string.h>
#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)
#ifndef __AVX2__
#define __AVX2__ 1
#endif
#define THIS_MEMORY eu_memory_v3
#include "eu_mem_lanes.h"
#pragma clang attribute pop
#endif
