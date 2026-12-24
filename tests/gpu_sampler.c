// Messages to the sampler on the host's GPU, against the same by the CPU
// (src/sampler.c): every kind that src/gpu/sampler.comp has, on textures of
// random shapes, formats and tiles, at random places. What isn't filtered has
// to be the same bit for bit, but for what makes floats of small numbers;
// what is may differ a little, and the test says how much.
//
// Then again, as far as programs do their messages themselves (made for what's
// bound there: src/gpu_code_sampler.c).
//
// By llvmpipe, like tests/gpu.c, or $GPU. $SEED, $CASES: others, and more.
// $ONLY: one kind of message, by its name. $WITHIN=1: only the second half, 0: the first.
#include "../src/gpu_run.h"
#include "gpu/memory.h"
#include "gpu/stand_in.h"
#include <math.h>
#include <stdio.h>
#include <unistd.h>

/** src/gpu_code.h's, which can't be included along with the renderer's: whoever stops leaves all registers; an invocation is a lane. */
bool gc_make(const struct gpu_ask *a, struct gpu_made *m, u32 how);
enum { KEEP_ALL = 1, BY_LANES = 2 };
/** (Not if the message isn't one that's done there.) */
static bool translated(const struct gpu_ask *a, struct gpu_made *m) { return a->textures_n != 0 && gc_make(a, m, KEEP_ALL | BY_LANES); }
/** The second half: messages are done within programs. */
static bool within;

static int checks, failures;
#define OK(good, ...)        \
  do {                       \
    checks++;                \
    if (!(good)) {           \
      if (failures++ < 20) { \
        printf("gpu: ");     \
        printf(__VA_ARGS__); \
        printf("\n");        \
      }                      \
    }                        \
  } while (0)

static u64 seed = 1;
static u32 any(u32 n) {
  seed = seed * 6364136223846793005ull + 1442695040888963407ull;
  return (u32)((seed >> 33) % n);
}
static float between(float a, float b) { return a + (b - a) * (float)any(1 << 20) / (1 << 20); }

enum { CODE = 0x100000, TEXELS = 0x10000000, TEXELS_BYTES = 8 * MIB, STATES = 0x20000000, STATES_BYTES = 4 * MIB, THREADS = 48 };
/** What memory's full of: any bits, floats of 32 bits, and of 16. */
enum { OF_BITS, OF_FLOATS, OF_HALVES, FILLINGS };
static u64 root, states_at, states_used;
static u8 *state_at(u64 va, u32 bytes) { return vram(c, states_at + (va - STATES), bytes, "the test"); }
static u64 state_new(u32 bytes) {
  states_used = (states_used + 63) & ~63ull;
  const u64 at = STATES + states_used;
  states_used += bytes;
  if (states_used > STATES_BYTES) bug("the test has too many states");
  memset(state_at(at, bytes), 0, bytes);
  return at;
}

/** Messages, by their types: parameters, and whether u, v and r are places of texels. */
static const struct sort {
  const char *name;
  u8 type, given;
  bool texels, filters;
} MESSAGES[] = {
    {"sample", 0, 3, false, true},       {"sample_b", 1, 4, false, true},     {"sample_l", 2, 4, false, true},     {"sample_c", 3, 4, false, true},
    {"sample_d", 4, 7, false, true},     {"sample_b_c", 5, 5, false, true},   {"sample_l_c", 6, 5, false, true},   {"ld", 7, 4, true, false},
    {"gather4", 8, 4, false, false},     {"resinfo", 10, 1, true, false},     {"gather4_l", 13, 5, false, false},  {"gather4_b", 14, 5, false, false},
    {"gather4_i", 15, 4, false, false},  {"gather4_c", 16, 5, false, false},  {"sample_lz", 24, 4, false, true},   {"sample_c_lz", 25, 5, false, true},
    {"ld_lz", 26, 3, true, false},       {"ld2dms_w", 28, 8, true, false},    {"ld2dms", 30, 5, true, false},      {"ld2dss", 31, 4, true, false},
    {"sample_po", 32, 4, false, true},   {"sample_po_lz", 56, 4, false, true},
};
/** What a register of a message has: for the kinds above, by the order that sampler.c's KINDS have. l: a level or a bias. */
static const char *const WHAT[] = {[0] = "uvri", [1] = "luvr", [2] = "luvr", [3] = "cuvr", [4] = "uddvddr", [5] = "cluvr", [6] = "cluvr", [7] = "uvlr", [8] = "uvri",
                                   [10] = "l", [13] = "luvri", [14] = "luvri", [15] = "uvri", [16] = "cuvri", [24] = "uvri", [25] = "cuvri", [26] = "uvr",
                                   [28] = "s0000uvr", [30] = "s0uvr", [31] = "suvr", [32] = "uvro", [56] = "uvro"};
enum { HEAD = 2, FIRST = 3, ANSWER = 30, GIVEN = 40 };

struct trial {
  const struct sort *kind;
  bool wide, small, small_back, header, bindless;
  /** Of 32 or 16, or of 8 that ask as 16 do. */
  u32 lanes;
  struct shader shader;
  struct surface surface;
  /** Tell it to somebody who has to look into it. */
  char what[300];
};

/** A surface whose texels are all within what's there. false: none came of it. */
static bool surface_new(struct trial *t, u32 *w, bool multisampled) {
  const struct format *const f = &FORMATS[any(FORMATS_COUNT)];
  if (f->codec > BC5 || f->bits > 128 || f->bits < 8) return false;
  for (int i = 0; i < 4; i++)
    if (f->c[i].bits > 32) return false;
  const u32 bytes = f->bits / 8;
  u32 type = any(4), tile = any(4);
  if (multisampled) type = TYPE_2D, tile = TILE64;
  if (f->across > 1 && type == TYPE_1D) type = TYPE_2D;
  if (type == TYPE_3D && tile == TILE_X) tile = TILE4;
  if (type == TYPE_1D) tile = LINEAR;
  if (multisampled && (bytes & (bytes - 1)) != 0) return false;
  if (tile != LINEAR && (bytes & (bytes - 1)) != 0) tile = LINEAR;
  const u32 width = 1 + any(any(2) ? 16 : 200), height = type == TYPE_CUBE ? width : type == TYPE_1D ? 1 : 1 + any(any(2) ? 16 : 200);
  const u32 depth = type == TYPE_3D ? 1 + any(20) : 1 + any(6);
  u32 most = 1;
  for (u32 n = width > height ? width : height; n > 1; n >>= 1) most++;
  const u32 levels = multisampled ? 1 : 1 + any(most), first = multisampled || any(3) != 0 ? 0 : any(levels);
  u32 pitch = ((width + f->across - 1) / f->across + 32) * bytes;
  const u32 wide = tile == TILE64 ? 4096 : tile == TILE_X ? 512 : tile == TILE4 ? 128 : 64;
  pitch = (pitch + wide - 1) / wide * wide;
  if (tile == LINEAR && bytes * 64 % 64 == 0) pitch = (pitch + bytes - 1) / bytes * bytes;
  memset(w, 0, 64);
  const u32 kind = f->c[0].type == CH_SF && f->c[0].bits == 32 ? OF_FLOATS : f->c[0].type == CH_SF && f->c[0].bits == 16 ? OF_HALVES : OF_BITS;
  put(w, SS_SurfaceType, type);
  put(w, SS_TileMode, tile);
  put(w, SS_SurfaceBaseAddress, TEXELS + kind * (u64)TEXELS_BYTES);
  put(w, SS_SurfacePitch, pitch - 1);
  put(w, SS_Width, width - 1);
  put(w, SS_Height, height - 1);
  put(w, SS_Depth, depth - 1);
  put(w, SS_SurfaceFormat, f->number);
  put(w, SS_SurfaceArray, type != TYPE_3D && (depth > 1 || any(2)));
  put(w, SS_SurfaceQPitch, type == TYPE_3D ? 64 : type == TYPE_1D ? 128 : 96);
  put(w, SS_MinimumArrayElement, type == TYPE_3D ? 0 : any(3));
  put(w, SS_SurfaceMinLOD, first);
  put(w, SS_MIPCountLOD, levels - first - 1);
  put(w, SS_SurfaceHorizontalAlignment, 1 + any(3));
  put(w, SS_SurfaceVerticalAlignment, 1 + any(3));
  put(w, SS_MipTailStartLOD, tile == TILE64 && any(2) ? any(levels) : 15);
  if (type == TYPE_CUBE) put(w, 0xa000, 0x3f);
  if (multisampled) {
    put(w, SS_NumberOfMultisamples, 1 + any(4));
    put(w, SS_MultisampledSurfaceStorageFormat, any(3) == 0);
  }
  static const u8 SELECTS[] = {0, 1, 4, 5, 6, 7};
  const bool plain = any(2);
  put(w, SS_ShaderChannelSelectRed, plain ? 4 : SELECTS[any(6)]);
  put(w, SS_ShaderChannelSelectGreen, plain ? 5 : SELECTS[any(6)]);
  put(w, SS_ShaderChannelSelectBlue, plain ? 6 : SELECTS[any(6)]);
  put(w, SS_ShaderChannelSelectAlpha, plain ? 7 : SELECTS[any(6)]);
  struct surface *const s = &t->surface;
  if (!surface_of(c, s, w, "the test")) return false;
  // Its last texel of each level is there, and all of the block it's in.
  for (u32 l = s->first_level; l < s->first_level + s->levels; l++) {
    const u32 x = (minified(s->width, l) - 1) / f->across, y = (minified(s->height, l) - 1) / f->down;
    const u32 z = type == TYPE_3D ? minified(s->depth, l) - 1 : s->first_layer + s->layers - 1;
    for (u32 k = 0; k < 8; k++) {
      const u64 at = surface_at(s, k & 1 ? x : 0, k & 2 ? y : 0, k & 4 ? z : 0, l, s->samples - 1, 0);
      if (at < s->base || at + 65536 * 4 > s->base + TEXELS_BYTES) return false;
    }
    if (tile != LINEAR && tile != TILE64 && (x + 1 + s->at[l].x) * bytes > pitch) return false;
  }
  snprintf(t->what, sizeof t->what, "%s of %ux%ux%u, %s, tiles %u, levels %u from %u, %u samples%s%s", (const char *[]){"1D", "2D", "3D", "cube"}[type], width, height, depth, f->name,
           tile, s->levels, first, s->samples, s->array ? ", an array" : "", plain ? "" : ", swizzled");
  return true;
}
static void sampler_new(struct trial *t, u32 *w, u32 border) {
  const bool texels = t->surface.type != TYPE_CUBE && any(8) == 0;
  static const u8 WRAPS[] = {0, 1, 2, 4, 5, 6}, MIPS[] = {0, 1, 3};
  // (Whole numbers between levels, or of several samples, are nothing anybody defines.)
  put(w, SAM_MinModeFilter, any(t->surface.floats ? 3 : 2));
  put(w, SAM_MagModeFilter, any(2));
  put(w, SAM_MipModeFilter, MIPS[any(t->surface.floats ? 3 : 2)]);
  put(w, SAM_TCXAddressControlMode, WRAPS[any(6)]);
  put(w, SAM_TCYAddressControlMode, WRAPS[any(6)]);
  put(w, SAM_TCZAddressControlMode, WRAPS[any(6)]);
  put(w, SAM_ShadowFunction, any(8));
  put(w, SAM_ReductionTypeEnable, any(4) == 0);
  put(w, SAM_ReductionType, any(4));
  put(w, SAM_NonNormalizedCoordinateEnable, texels);
  put(w, SAM_SRGBDECODE, any(4) == 0);
  put(w, SAM_MaximumAnisotropy, any(8));
  put(w, SAM_TextureLODBias, any(3) ? 0 : any(1 << 10));
  put(w, SAM_MinLOD, any(3) ? 0 : any(1 << 10));
  put(w, SAM_MaxLOD, any(3) ? 14 << 8 : any(1 << 10));
  put(w, SAM_BorderColorPointer, border);
}

/** A register of parameters: smooth from one pixel to the next, more or less, or anything. */
static void fill(const struct trial *t, u8 *to, char what, u32 lanes) {
  const struct surface *const s = &t->surface;
  const float from = between(-1.5f, 2.5f), across = between(-0.2f, 0.2f) * (any(3) == 0), down = between(-0.05f, 0.05f), level = between(-1, 6);
  const u32 size = what == 'u' ? s->width : what == 'v' ? s->height : s->depth;
  const bool wild = any(3) == 0;
  for (u32 l = 0; l < lanes; l++) {
    float f = 0;
    i32 n = 0;
    u32 raw = 0;
    bool is_raw = false;
    switch (what) {
    case 'u':
    case 'v':
    case 'r':
      f = wild ? between(-1.5f, 2.5f) : from + across * (float)(l & 1) + down * (float)(l >> 1 & 1) + 0.03f * (float)(l / 4);
      if (what == 'r' && s->type == TYPE_2D) f = between(-1, 7);
      if (what == 'v' && s->type == TYPE_1D) f = between(-1, 7);
      if (any(16) == 0) f = (float)(i32)f;
      n = (i32)any(size + 3) - 1;
      break;
    case 'd': f = between(-0.1f, 0.1f) * (wild ? 1 : 0.1f); break;
    case 'l': f = wild ? between(-2, 7) : level, n = (i32)any(s->levels + 1); break;
    case 'i': f = (float)any(4); break;
    case 'c': f = between(-0.2f, 1.2f); break;
    case 's': n = (i32)any(s->samples + 1); break;
    case 'o': raw = any(1 << 12), is_raw = true; break;
    default: break;
    }
    if (t->small) {
      const u16 v = is_raw ? (u16)raw : t->kind->texels ? (u16)n : float_to_half(f);
      memcpy(to + l * 2, &v, 2);
    } else {
      if (what == 'l' && !t->kind->texels && s->type == TYPE_CUBE && s->array) {
        u32 v;
        memcpy(&v, &f, 4);
        v = (v & ~511u) | any(5);
        memcpy(to + l * 4, &v, 4);
        continue;
      }
      if (is_raw) memcpy(to + l * 4, &raw, 4);
      else if (t->kind->texels) memcpy(to + l * 4, &n, 4);
      else memcpy(to + l * 4, &f, 4);
    }
  }
}

static void field(u32 *words, u32 high, u32 low, u32 v) {
  for (u32 n = 0; n <= high - low; n++) words[(low + n) / 32] |= (v >> n & 1) << (low + n) % 32;
}
/** The message, of some type. */
static void message_new(const struct trial *t, u32 *words, u32 slot, u32 type) {
  const struct sort *const k = t->kind;
  const u32 grfs = t->wide && !t->small ? 2 : 1, back = t->wide && !t->small_back ? 2 : 1, mode = (t->small ? 5 : 1) + t->wide;
  const u32 header = t->header, many = header + k->given * grfs, first = many > 15 ? 15 : header + grfs;
  const u32 d = slot | 1u << 8 | (type & 31u) << 12 | (mode & 3) << 17 | header << 19 | 4 * back << 20 | first << 25 | (mode >> 2) << 29 | (u32)t->small_back << 30 |
                (u32)(type >> 5) << 31;
  // (As eu_decode.c has a `send`: to the sampler, 2.)
  field(words, 6, 0, 0x31);
  field(words, 17, 8, 0x320); // ($0)
  field(words, 20, 18, t->lanes == 32 ? 5 : t->lanes == 16 ? 4 : 3);
  if (any(4) == 0) field(words, 27, 26, 1), field(words, 28, 28, any(2));
  field(words, 95, 92, 2);
  field(words, 63, 56, ANSWER);
  field(words, 50, 50, 1);
  field(words, 79, 72, FIRST - header);
  field(words, 66, 66, 1);
  if (many > first) field(words, 111, 104, FIRST - header + first), field(words, 98, 98, 1);
  field(words, 103, 99, many - first);
  field(words, 123, 122, d >> 30);
  field(words, 71, 67, d >> 25);
  field(words, 55, 51, d >> 20);
  field(words, 121, 113, d >> 11);
  field(words, 91, 81, d);
}
/** The program: the message, another one that only the CPU does (it's never come to), and the thread's end. */
static void program_new(const struct trial *t, u32 *words, u32 slot) {
  message_new(t, words, slot, t->kind->type);
  message_new(t, words + 4, slot, 9);
  // (As a program ends that has nothing to say: tests/gpu.c's.)
  static const u32 END[] = {0x800c0031, 0x00000004, 0x3020000c, 0x00000000};
  memcpy(words + 8, END, sizeof END);
}

/** How far floats are apart, of what they are or of 1, whichever is more. */
static u32 bad;
static struct {
  double most;
  char where[400];
  u64 numbers, different;
} filtered, plain, integers;
static void compare(const struct trial *t, u32 thread, const struct thread *a, const struct thread *b) {
  const struct surface *const s = &t->surface;
  const u32 numbers = 4 * (t->wide ? 32 : 16);
  const bool floats = s->floats && t->kind->type != 10;
  for (u32 n = 0; n < numbers; n++) {
    u32 x = 0, y = 0;
    float f, g;
    if (t->small_back) {
      memcpy(&x, (const u8 *)a->grf + ANSWER * GRF_BYTES + n * 2, 2);
      memcpy(&y, (const u8 *)b->grf + ANSWER * GRF_BYTES + n * 2, 2);
      f = half_to_float((u16)x), g = half_to_float((u16)y);
    } else {
      memcpy(&x, (const u8 *)a->grf + ANSWER * GRF_BYTES + n * 4, 4);
      memcpy(&y, (const u8 *)b->grf + ANSWER * GRF_BYTES + n * 4, 4);
      memcpy(&f, &x, 4);
      memcpy(&g, &y, 4);
    }
    typeof(filtered) *const to = !floats ? (void *)&integers : t->kind->filters ? (void *)&filtered : (void *)&plain;
    to->numbers++;
    // (A texel that's no number, by the format's floats: which is the least of it and others isn't said for shaders.)
    if (x == y || (floats && f != f && g != g) || (t->kind->filters && floats && (f != f || g != g))) continue;
    to->different++;
    bad += !floats || fabs((double)f - (double)g) > 0.004 * fmax(1, fabs((double)f));
    const double apart = !floats ? 1e9 : fabs((double)f - (double)g) / fmax(1, fabs((double)f));
    if (!(apart <= to->most)) {
      to->most = apart != apart ? 1e9 : apart;
      snprintf(to->where, sizeof to->where, "%s, %s, %u lanes%s%s%s, thread %u, number %u: %g (%08x), and by the CPU %g (%08x)", t->kind->name, t->what, t->lanes,
               t->small ? ", halves" : "", t->small_back ? ", halves back" : "", t->header ? ", a header" : "", thread, n, (double)f, x, (double)g, y);
    }
  }
}

static struct gpu *g;
static u32 cases, left, elsewhere;
/** One message: threads by the GPU, and then by the CPU. */
static void one(struct worker *w, struct trial *t, struct gpu_program *p) {
  static u8 begun[THREADS][GIVEN][GRF_BYTES];
  const u32 lanes = t->lanes;
  struct gpu_batch b = {.program = p, .shader = &t->shader, .threads = THREADS};
  if (!gpu_batch_new(g, &b)) bug("no room for a batch");
  const u32 grfs = t->wide && !t->small ? 2 : 1;
  for (u32 n = 0; n < THREADS; n++) {
    for (u32 r = 0; r < GIVEN; r++)
      for (u32 k = 0; k < GRF_BYTES; k++) begun[n][r][k] = (u8)any(256);
    if (t->header) {
      u32 *const h = (u32 *)(void *)begun[n][HEAD];
      h[2] = any(1 << 18) & (any(2) ? 0x30000 : 0x3ffff);
      if ((h[2] >> 12 & 15) == 15) h[2] &= ~0xf000u;
      h[3] = 32;
    }
    for (u32 k = 0; k < t->kind->given; k++) fill(t, begun[n][FIRST + k * grfs], WHAT[t->kind->type][k], lanes);
    b.starts[n] = (struct gpu_start){.lanes = any(3) != 0 ? (u32)((1ull << lanes) - 1) : any(1 << 16) | 1, .number = n};
    memcpy(b.given[0] + (size_t)n * GIVEN * GRF_BYTES, begun[n], sizeof begun[n]);
  }
  gpu_batch_begin(g, &b, w);
  OK(gpu_batch_end(g, &b, w), "the GPU's lost");
  static struct thread by_gpu, by_cpu;
  u32 went = 0;
  for (u32 n = 0; n < THREADS; n++) {
    const u32 mask = b.starts[n].lanes;
    // (One that has done nothing yet, and can't, is the CPU's as a whole.)
    if (within && b.hows[n] == GPU_LOST) continue;
    OK(b.hows[n] == GPU_STOPPED, "%s: a thread ended as %u", t->what, b.hows[n]);
    if (b.hows[n] != GPU_STOPPED) return;
    if (b.lefts[n].ip != 16) continue;
    went++;
    thread_begin(w, &by_gpu, &t->shader, n, mask);
    grf_given(&by_gpu, 0, GIVEN);
    gpu_batch_thread(&b, n, w, &by_gpu);
    thread_begin(w, &by_cpu, &t->shader, n, mask);
    struct user of = {w, &t->shader};
    by_cpu.of = &of;
    grf_given(&by_cpu, 0, GIVEN);
    memcpy(by_cpu.grf, begun[n], sizeof begun[n]);
    // (Flags are 0 when it begins, so what's predicated is none or all.)
    memset(by_cpu.at, 0, sizeof by_cpu.at);
    eu_resume(&by_cpu, (u32[4]){0}, (u32[8]){0});
    eu_run(c, &by_cpu, 1);
    OK(by_cpu.ip == 16, "%s: the CPU's thread is at %x", t->what, by_cpu.ip);
    // (A program that does it itself leaves only what it has to do with.)
    u32 changed = 0;
    for (u32 r = 0; r < GIVEN; r++)
      if ((r < ANSWER || r >= ANSWER + 8) && (!within || p->made.kept[r / 64] >> r % 64 & 1)) changed += memcmp(by_cpu.grf[r], by_gpu.grf[r], GRF_BYTES) != 0;
    OK(changed == 0, "%s, %s: other registers were changed", t->kind->name, t->what);
    compare(t, n, &by_gpu, &by_cpu);
  }
  if (bad != 0 && getenv("LOUD") != NULL) printf("%u wrong: %s, %s\n", bad, t->kind->name, t->what);
  bad = 0;
  left += went != THREADS;
  if (went != THREADS && getenv("LOUD") != NULL) printf("left to the CPU: %s, %s: why %u at %llx\n", t->kind->name, t->what, b.lefts[0].why, (unsigned long long)b.lefts[0].address);
}
static void work(struct worker *w, void *arg) {
  if (w->n != 0) return;
  const u32 many = getenv("CASES") != NULL ? (u32)atoi(getenv("CASES")) % 65 : 12;
  const char *const only = getenv("ONLY");
  // (A thread is a subgroup, for those that do it themselves: llvmpipe has smaller ones only.)
  const bool may_be_wide = !within || gpu_device_can(g->d)->subgroup_most >= 32, few = within && gpu_device_can(g->d)->subgroup_most < 16;
  // (One form of each, and not all: each is a pipeline of its own to compile. But those that programs do are other programs each time anyway.)
  static struct trial trials[COUNT(MESSAGES)][64];
  static u64 programs[COUNT(MESSAGES)][64];
  for (u32 m = 0; m < COUNT(MESSAGES); m++)
    for (u32 k = 0; k < (within ? many : 1); k++) {
      struct trial *const t = &trials[m][k];
      *t = (struct trial){.kind = &MESSAGES[m], .wide = any(2) && may_be_wide, .small_back = any(3) == 0, .header = any(2) && !within};
      t->small = any(3) == 0 && t->kind->type != 32 && t->kind->type != 56;
      if (t->kind->given * (t->wide && !t->small ? 2 : 1) > 24) t->wide = false;
      t->lanes = t->wide ? 32 : few ? 8 : 16;
      programs[m][k] = state_new(64);
      program_new(t, (u32 *)(void *)state_at(programs[m][k], 64), 3);
    }
  for (u32 m = 0; m < COUNT(MESSAGES); m++) {
    if (only != NULL && strcmp(only, MESSAGES[m].name) != 0) continue;
    struct gpu_program *p = NULL;
    for (u32 k = 0; k < many; k++) {
      struct trial t = trials[m][within ? k : 0];
      const u64 code = programs[m][within ? k : 0] - STATES + CODE;
      u32 ss[16];
      while (!surface_new(&t, ss, t.kind->type >= 28 && t.kind->type <= 31)) continue;
      const u64 tables = state_new(64), states = state_new(64), samplers = state_new(64), border = state_new(64);
      memcpy(state_at(states, 64), ss, 64);
      *(u32 *)(void *)(state_at(tables, 64) + 12) = (u32)(states - STATES);
      for (int i = 0; i < 4; i++) *(float *)(void *)(state_at(border, 64) + i * 4) = between(0, 1);
      sampler_new(&t, (u32 *)(void *)(state_at(samplers, 64) + 16), (u32)(border - STATES) >> 6);
      sampler_new(&t, (u32 *)(void *)(state_at(samplers, 64) + 48), (u32)(border - STATES) >> 6);
      t.shader = (struct shader){.kind = "test", .instructions = code, .surfaces = STATES, .binding_table = tables, .samplers = samplers, .slots = 4,
                                 .dynamic = STATES, .cr0 = 0x400};
      if (t.header) t.shader.dynamic = samplers, memmove(state_at(samplers, 64) + 48, state_at(samplers, 64) + 16, 16);
      surfaces_forget(w);
      // (Memory was changed: the guest would have said so.)
      gpu_look(c);
      w->reach.faulted = false;
      struct gpu_ask a = {.grfs = 256, .lanes = t.lanes, .cr0 = 0x400, .given = {{GPU_THREAD, 0, GIVEN}}};
      // (It's waited for.)
      p = gpu_program_of(g, w, &t.shader, &a);
      if (within && p == NULL) {
        elsewhere++;
        continue;
      }
      if (p == NULL || (!within && p->links_n == 0)) {
        OK(false, "%s: there's no pipeline for it", t.kind->name);
        break;
      }
      cases++;
      one(w, &t, p);
    }
  }
}
int main(void) {
  const char *const name = getenv("GPU") != NULL ? getenv("GPU") : "llvmpipe";
  char why[200];
  struct gpu_device *const d = gpu_device_open(name, why, sizeof why);
  if (d == NULL) {
    printf("gpu: left out: %s\n", why);
    return 0;
  }
  gpu_device_close(d);
  if (getenv("SEED") != NULL) seed = strtoull(getenv("SEED"), NULL, 0);
  c->o.monitor = MONITOR_NONE;
  c->o.gpu = true;
  c->o.gpu_name = name;
  card_new(c);
  root = take(PAGE, PAGE);
  states_at = take(STATES_BYTES, 2 * MIB);
  map(root, STATES, states_at, STATES_BYTES, NEAR);
  // (The programs are in the same memory, but nothing else is where they are.)
  map(root, CODE, states_at, STATES_BYTES, NEAR);
  for (u32 k = 0; k < FILLINGS; k++) {
    const u64 at = take(TEXELS_BYTES, 2 * MIB);
    for (u64 n = 0; n < TEXELS_BYTES; n += 2 * MIB) *entry(root, TEXELS + k * (u64)TEXELS_BYTES + n, true) = (at + n) | 0x80 | NEAR;
    u32 *const to = (u32 *)(void *)vram(c, at, TEXELS_BYTES, "the test");
    for (u32 n = 0; n < TEXELS_BYTES / 4; n++) {
      const float f = between(-2, 2);
      if (k == OF_BITS) to[n] = any(~0u);
      else if (k == OF_FLOATS) memcpy(&to[n], &f, 4);
      else to[n] = (u32)float_to_half(f) << 16 | float_to_half(between(-2, 2));
    }
  }
  static struct context x;
  x.c = c;
  x.engine = CCS0;
  x.job = (struct job){.engine = CCS0, .who = "ccs0", .space = {root, 1}};
  struct pool *const p = pool_new(c);
  for (int half = 0; half < 2; half++) {
    if (getenv("WITHIN") != NULL && atoi(getenv("WITHIN")) != half) continue;
    within = half;
    gpu_translate = within ? translated : stops;
    g = gpu_of(c);
    if (g == NULL) bug("the GPU went");
    g->always = true;
    cases = left = elsewhere = 0;
    states_used = 0;
    memset(&filtered, 0, sizeof filtered);
    memset(&plain, 0, sizeof plain);
    memset(&integers, 0, sizeof integers);
    enum result r = pool_start(p, &x, work, NULL);
    while (r == MORE) r = pool_more(p);
    OK(r == DONE, "a fault");
    OK(gpu_device_mistakes(g->d) == 0, "Vulkan was used wrongly, %u times", gpu_device_mistakes(g->d));
    const struct {
      const char *what;
      typeof(filtered) *n;
      double most;
    } ALL[] = {{"whole numbers", (void *)&integers, 0}, {"texels' floats", (void *)&plain, within ? 1e-7 : 1e-3}, {"what's filtered", &filtered, 1e-2}};
    for (u32 k = 0; k < COUNT(ALL); k++) {
      OK(ALL[k].n->most <= ALL[k].most, "%s are up to %g apart: %s", ALL[k].what, ALL[k].n->most, ALL[k].n->where);
      if (getenv("LOUD") != NULL)
        printf("%s: %llu of %llu differ, by %g at most (%s)\n", ALL[k].what, (unsigned long long)ALL[k].n->different, (unsigned long long)ALL[k].n->numbers, ALL[k].n->most,
               ALL[k].n->where);
    }
    gpu_free(g);
    if (within) printf("gpu_sampler: %u messages within programs, %u with threads left to the CPU; for %u others there's no such program\n", cases, left, elsewhere);
    else printf("gpu_sampler: %u messages of %u threads, %u left to the CPU\n", cases, THREADS, left);
  }
  printf("gpu_sampler: %d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
