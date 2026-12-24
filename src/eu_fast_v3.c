// The same for x86-64 CPUs with AVX2, FMA and halves (x86-64-v3): only called where they are.
#ifdef __x86_64__
#include "eu.h"
#include "eu_float.h"
#include <immintrin.h>
#include <string.h>
#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)
#ifndef __AVX2__
#define __AVX2__ 1
#endif
#ifndef __F16C__
#define __F16C__ 1
#endif
#define THIS_FAST eu_fast_v3
#include "eu_lanes.h"
#pragma clang attribute pop
#endif
