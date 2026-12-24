// The sampler, and typed memory: eight lanes at once against one lane after
// the other, on surfaces, samplers and messages made at random; and how fast
// it is. Either way has memory of its own, as some messages write.
//
//   sampler                all of it
//   sampler N              with N messages at random (SAMPLER_SEED=N: others)
//   sampler speed [NAME]   how long a message of sixteen lanes takes, either way: nanoseconds, and the CPU's cycles and instructions, which
//                          whatever else the computer does changes less (those whose names begin so)
#include "../src/gt.h"
#include "../src/sampler.h"
#include <linux/perf_event.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/** (main.c has it, which isn't in here.) */
static struct card card;
static struct card *const c = &card;
static struct context x, x_fast;
static struct user user_slow, user_fast;
static struct worker w_slow, w_fast;
static struct shader shader;
static struct thread t_slow, t_fast;
static int failures;

// ---------------------------------------------------------------- chance

static u64 seed = 1;
static u32 any(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return (u32)(seed >> 16);
}
static u32 below(u32 n) { return n == 0 ? 0 : any() % n; }
static bool one_in(u32 n) { return below(n) == 0; }
static float between(float a, float b) { return a + (b - a) * (float)(any() & 0xffffff) / 16777216.0f; }

// ---------------------------------------------------------------- memory

/** What shaders see: the states; texels, whose pages are anywhere; and texels with pages that aren't there. */
enum { STATES = 0x10000000, STATES_SIZE = 64 * 1024 };
static const u64 TEXELS = 0x100000000, HOLES = 0x200000000;
enum { TEXELS_SIZE = 32 * 1024 * 1024, HOLES_SIZE = 4 * 1024 * 1024 };
static u32 taken = 0x100000;
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  memset(vram(c, at, taken - at, "the test"), 0, taken - at);
  return at;
}
static void map(u32 top, u64 va, u64 to) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u64 *e = (u64 *)(void *)vram(c, table + (u32)(va >> (12 + 9 * level)) % 512 * 8, 8, "the test");
    if (*e == 0) *e = take(PAGE) | 3;
    table = (u32)*e & ~(PAGE - 1);
  }
  *(u64 *)(void *)vram(c, table + (u32)(va >> 12) % 512 * 8, 8, "the test") = to | 0x803;
}
static u8 *states;
/** scattered: pages that are beside each other for a shader aren't in memory, as after a while with most drivers' small textures. */
static void memory(struct context *of, u64 texels, bool scattered) {
  const u32 top = take(PAGE);
  const u64 low = 64 * MIB;
  for (u32 at = 0; at < STATES_SIZE; at += PAGE) map(top, STATES + at, low + at);
  states = vram(c, low, STATES_SIZE, "the test");
  const u32 n = TEXELS_SIZE / PAGE;
  for (u32 i = 0; i < n; i++) map(top, TEXELS + (u64)i * PAGE, texels + (u64)(scattered ? i * 2557u % n : i) * PAGE);
  for (u32 i = 0; i < HOLES_SIZE / PAGE; i++)
    if (i * 7919u % 41 != 5) map(top, HOLES + (u64)i * PAGE, texels + (u64)i * PAGE);
  u32 *p = (u32 *)(void *)vram(c, texels, TEXELS_SIZE, "the test");
  for (u32 i = 0; i < TEXELS_SIZE / 4; i++) {
    // Any bits; ordinary floats; ordinary halves.
    const u32 kind = i / 512 % 8;
    p[i] = kind == 6 ? as_bits(between(-2, 2)) : kind == 7 ? (u32)float_to_half(between(-2, 2)) << 16 | float_to_half(between(0, 9)) : any();
  }
  of->job.space.root = top;
  of->job.space.asid = 1;
}
static const u64 SLOW_TEXELS = 128 * MIB, FAST_TEXELS = 192 * MIB;
/** (Everything that was written, once at the end: after each message it's only looked at where its pages are known.) */
static void memory_compare(void) {
  if (memcmp(vram(c, SLOW_TEXELS, TEXELS_SIZE, "the test"), vram(c, FAST_TEXELS, TEXELS_SIZE, "the test"), TEXELS_SIZE) != 0 && failures++ < 20)
    printf("what's written isn't the same\n");
}
static void forget_pages(void) {
  reach_new(&w_slow.reach, c, &x.job);
  reach_new(&w_fast.reach, c, &x_fast.job);
}

/** Puts a field of a state. */
static void put(u32 *w, u32 field, u64 v) {
  const u32 at = field & 0x1fff, bits = (field >> 13 & 63) + 1, kind = field >> 19 & 7;
  if (kind == 3) v >>= at % 32;
  for (u32 i = 0; i < bits; i++) {
    const u32 b = at + i;
    w[b / 32] = (w[b / 32] & ~BIT(b % 32)) | (u32)(v >> i & 1) << b % 32;
  }
}

// ---------------------------------------------------------------- states

enum { SURFACE_AT = 0x1000, TABLE_AT = 0x2000, SAMPLER_AT = 0x3000, BORDER_AT = 0x4000 };
struct picture {
  enum surface_type type;
  enum tile_mode tile;
  u32 format, width, height, depth, levels, first_level, first_layer, samples, tail, pitch, layer, halign, valign;
  bool array, interleaved;
  u8 select[4];
  float least_level;
  u64 base;
};
static u32 log2_of(u32 n) { return n <= 1 ? 0 : 31 - (u32)__builtin_clz(n); }
/** Fills in what's 0 of a picture: how large its rows and layers have to be. */
static void lay(struct picture *p) {
  const struct format *f = format_of(p->format);
  const u32 bytes = f->bits / 8 == 0 ? 1 : f->bits / 8;
  const u32 across = (p->width * (p->interleaved ? 4 : 1) + f->across - 1) / f->across, down = (p->height * (p->interleaved ? 4 : 1) + f->down - 1) / f->down;
  // (Levels from the second on lie beside each other below the first.)
  const u32 wide = (p->levels + p->first_level > 1 ? across + across / 2 + 64 : across) * bytes;
  const u32 tile = p->tile == TILE64 ? 1024 : p->tile == TILE_X ? 512 : p->tile == TILE4 ? 128 : p->type == TYPE_BUFFER ? 1 : bytes;
  if (p->pitch == 0) p->pitch = p->type == TYPE_BUFFER ? bytes : round_up(wide, tile);
  if (p->layer == 0) p->layer = round_up(p->levels + p->first_level > 1 ? down * 2 + 32 : down, p->tile == TILE64 ? 256 : 32);
}
static void put_picture(const struct picture *p) {
  u32 w[16] = {0};
  put(w, SS_SurfaceType, p->type);
  put(w, SS_TileMode, p->tile);
  put(w, SS_SurfaceFormat, p->format);
  put(w, SS_SurfaceBaseAddress, p->base);
  put(w, SS_SurfacePitch, p->pitch - 1);
  put(w, SS_SurfaceQPitch, p->layer / 4);
  if (p->type == TYPE_BUFFER) {
    const u32 n = p->width - 1;
    put(w, SS_Width, n & 0x7f);
    put(w, SS_Height, n >> 7 & 0x3fff);
    put(w, SS_Depth, n >> 21);
  } else {
    put(w, SS_Width, p->width - 1);
    put(w, SS_Height, p->height - 1);
    put(w, SS_Depth, p->depth - 1);
  }
  put(w, SS_SurfaceArray, p->array);
  put(w, SS_NumberOfMultisamples, log2_of(p->samples));
  put(w, SS_AuxiliarySurfaceMode, p->samples > 1 && !p->interleaved ? 2 : 0);
  put(w, SS_MultisampledSurfaceStorageFormat, p->interleaved);
  put(w, SS_MinimumArrayElement, p->first_layer);
  put(w, SS_SurfaceMinLOD, p->first_level);
  put(w, SS_MIPCountLOD, p->levels - 1);
  put(w, SS_MipTailStartLOD, p->tail);
  put(w, SS_SurfaceHorizontalAlignment, p->halign);
  put(w, SS_SurfaceVerticalAlignment, p->valign);
  put(w, SS_ShaderChannelSelectRed, p->select[0]);
  put(w, SS_ShaderChannelSelectGreen, p->select[1]);
  put(w, SS_ShaderChannelSelectBlue, p->select[2]);
  put(w, SS_ShaderChannelSelectAlpha, p->select[3]);
  put(w, SS_ResourceMinLOD, (u32)(p->least_level * 256));
  if (p->type == TYPE_CUBE) w[0] |= 0x3f;
  memcpy(states + SURFACE_AT, w, sizeof w);
  surfaces_forget(&w_slow);
  surfaces_forget(&w_fast);
}
struct filter {
  u32 mag, min, mip, wrap[3], shadow, reduction, aniso;
  bool reduces, texels, keeps_srgb;
  float bias, low, high;
};
static void put_filter(const struct filter *f, const union texel *border) {
  u32 w[4] = {0};
  put(w, SAM_MagModeFilter, f->mag);
  put(w, SAM_MinModeFilter, f->min);
  put(w, SAM_MipModeFilter, f->mip);
  put(w, SAM_TCXAddressControlMode, f->wrap[0]);
  put(w, SAM_TCYAddressControlMode, f->wrap[1]);
  put(w, SAM_TCZAddressControlMode, f->wrap[2]);
  put(w, SAM_ShadowFunction, f->shadow);
  put(w, SAM_ReductionTypeEnable, f->reduces);
  put(w, SAM_ReductionType, f->reduction);
  put(w, SAM_NonNormalizedCoordinateEnable, f->texels);
  put(w, SAM_SRGBDECODE, f->keeps_srgb);
  put(w, SAM_TextureLODBias, (u64)(i64)(f->bias * 256));
  put(w, SAM_MinLOD, (u32)(f->low * 256));
  put(w, SAM_MaxLOD, (u32)(f->high * 256));
  put(w, SAM_MaximumAnisotropy, f->aniso);
  put(w, SAM_BorderColorPointer, BORDER_AT);
  memcpy(states + SAMPLER_AT, w, sizeof w);
  memcpy(states + BORDER_AT, border, 16);
}

// ---------------------------------------------------------------- messages

/** Where a payload begins among a thread's registers, and where what comes back goes. */
enum { PAYLOAD = 40, SECOND = 80, BACK = 120 };
struct asking {
  u32 type, mode, header, h2, given, back, lanes, split, to;
  bool small_back;
};
static struct message message_of(struct thread *t, const struct asking *a) {
  const bool small = a->mode >= 5, wide = a->mode == 2 || a->mode == 6;
  const u32 grfs = small ? 1 : wide ? 2 : 1, all = a->header + a->given * grfs;
  struct message m = {.sfid = 2, .width = wide ? 32 : 16, .lanes = a->lanes};
  m.descriptor = a->type << 12 | (a->type >> 5) << 31 | (a->mode & 3) << 17 | (a->mode >> 2) << 29 | a->header << 19 | (u32)a->small_back << 30;
  m.from[0] = t->grf[PAYLOAD];
  m.from_grfs[0] = least(all, a->split);
  m.from[1] = t->grf[SECOND];
  m.from_grfs[1] = all - m.from_grfs[0];
  m.to = t->grf[a->to];
  m.to_grfs = a->back;
  return m;
}
struct typing;
static struct message typed_of(struct thread *t, const struct typing *a);
/** Puts a parameter's register r (counted from the payload's first). */
static void put_register(const struct asking *a, u32 r, const void *from) {
  memcpy(t_slow.grf[r < a->split ? PAYLOAD + r : SECOND + r - a->split], from, GRF_BYTES);
}
static void put_parameter(const struct asking *a, u32 n, const u32 *v) {
  if (n >= a->given) return;
  if (a->mode >= 5) {
    u16 h[32] = {0};
    const u32 kind = KINDS[a->type].kind;
    for (u32 l = 0; l < (a->mode == 6 ? 32 : 16); l++) h[l] = kind == FETCH || kind == ASK_SIZE ? (u16)v[l] : float_to_half(as_float(v[l]));
    put_register(a, a->header + n, h);
    return;
  }
  const u32 grfs = a->mode == 2 ? 2 : 1;
  for (u32 i = 0; i < grfs; i++) put_register(a, a->header + n * grfs + i, v + i * 16);
}

// -------------------------------------------------------- one against the other

static char *said;
static size_t said_n;
/** What was said since the last time, without when it was. The caller frees it. */
static char *what_was_said(void) {
  fflush(stderr);
  char *out = calloc(1, said_n + 1);
  if (said != NULL)
    for (const char *p = said; p < said + said_n && *p != 0;) {
      const char *end = strchrnul(p, '\n');
      if (end - p > 13) strncat(out, p + 13, (size_t)(end - p - 12));
      p = *end == 0 ? end : end + 1;
    }
  rewind(stderr);
  if (said_n > 0) {
    fputc(0, stderr);
    fflush(stderr);
    rewind(stderr);
  }
  say_forget(c);
  return out;
}
static const char *describe(const struct picture *p, const struct filter *f, const struct asking *a) {
  static char s[600];
  snprintf(s, sizeof s,
           "%s mode %u h%u %08x given %u back %u%s lanes %08x of a %s type %d tile %d %ux%ux%u levels %u+%u layers from %u tail %u samples %u%s "
           "pitch %u layer %u%s least %g select %u%u%u%u; min %u mag %u mip %u wrap %u%u%u shadow %u red %d%u texels %d bias %g %g..%g aniso %u",
           KINDS[a->type].name, a->mode, a->header, a->h2, a->given, a->back, a->small_back ? " small" : "", a->lanes, format_of(p->format)->name, p->type,
           p->tile, p->width, p->height, p->depth, p->first_level, p->levels, p->first_layer, p->tail, p->samples, p->interleaved ? "i" : "", p->pitch,
           p->layer, p->array ? " array" : "", (double)p->least_level, p->select[0], p->select[1], p->select[2], p->select[3], f->min, f->mag, f->mip,
           f->wrap[0], f->wrap[1], f->wrap[2], f->shadow, f->reduces, f->reduction, f->texels, (double)f->bias, (double)f->low, (double)f->high, f->aniso);
  return s;
}
static u64 nans;
/** Of two numbers that are none, which one a sum has is the compiler's to say, if it's only that. */
static bool same_enough(u32 a, u32 b, bool halves) {
  if (!halves) return as_float(a) != as_float(a) && as_float(b) != as_float(b);
  bool same = true;
  for (u32 i = 0; i < 32; i += 16) same &= (a >> i & 0xffff) == (b >> i & 0xffff) || ((a >> i & 0x7fff) > 0x7c00 && (b >> i & 0x7fff) > 0x7c00);
  return same;
}
/** A typed message. */
struct typing {
  u32 op, mask, given, back, lanes, width, split, to;
};
static const char *describe_typed(const struct picture *p, const struct typing *a) {
  static const struct filter none;
  const struct asking as = {.lanes = a->lanes};
  static char s[800];
  snprintf(s, sizeof s, "typed op %u mask %x width %u given %u back %u split %u to r%u, not a %s", a->op, a->mask, a->width, a->given, a->back, a->split, a->to,
           describe(p, &none, &as));
  return s;
}
static struct message typed_of(struct thread *t, const struct typing *a) {
  enum { BY_TABLE = 3 };
  const u32 grfs = a->width / 16, parts = a->op == 6 ? (u32)__builtin_popcount(a->mask) : a->op >= 8 ? 2 : 0, all = (a->given + parts) * grfs;
  struct message m = {.sfid = 13, .width = a->width, .lanes = a->lanes};
  m.descriptor = a->op | 2 << 7 | 2 << 9 | a->mask << 12 | (u32)BY_TABLE << 29;
  m.from[0] = t->grf[PAYLOAD];
  m.from_grfs[0] = least(all, a->split);
  m.from[1] = t->grf[SECOND];
  m.from_grfs[1] = all - m.from_grfs[0];
  m.to = a->back == 0 ? NULL : t->grf[a->to];
  m.to_grfs = a->back;
  return m;
}
/** Has both ways do a message, whose payload is in t_slow. (typed: or it's a sampler's, by f and a.) */
static void compare(const struct picture *p, const struct filter *f, const struct asking *a, const struct typing *typed) {
#define WHAT (typed != NULL ? describe_typed(p, typed) : describe(p, f, a))
  memcpy(t_fast.grf, t_slow.grf, sizeof t_fast.grf);
  const struct message ms = typed != NULL ? typed_of(&t_slow, typed) : message_of(&t_slow, a), mf = typed != NULL ? typed_of(&t_fast, typed) : message_of(&t_fast, a);
  // (Pages that were found are kept for a while, and then looked for again.)
  if (one_in(4)) forget_pages();
  const bool good_slow = (typed != NULL ? typed_slow : sampler_slow)(c, &t_slow, &ms);
  char *const said_slow = what_was_said();
  const bool good_fast = (typed != NULL ? typed_message : sampler_message)(c, &t_fast, &mf);
  char *const said_fast = what_was_said();
  bool same = good_slow == good_fast && w_slow.reach.faulted == w_fast.reach.faulted && w_slow.reach.fault == w_fast.reach.fault &&
              w_slow.reach.writing == w_fast.reach.writing && strcmp(said_slow, said_fast) == 0;
  if (!same && failures++ < 20)
    printf("it's %d (fault %llx), not %d (fault %llx): %s\n  it says \"%s\", not \"%s\"\n", good_fast, (unsigned long long)w_fast.reach.fault, good_slow,
           (unsigned long long)w_slow.reach.fault, WHAT, said_fast, said_slow);
  free(said_slow);
  free(said_fast);
  if (same && good_slow) {
    const u32 *s = (const u32 *)(const void *)t_slow.grf, *n = (const u32 *)(const void *)t_fast.grf;
    for (u32 i = 0; i < sizeof t_slow.grf / 4; i++) {
      if (s[i] == n[i]) continue;
      const float was = as_float(s[i]), is = as_float(n[i]);
      if (typed == NULL && same_enough(s[i], n[i], a->small_back)) {
        nans++;
        continue;
      }
      if (failures++ < 20) printf("r%u.%u is %08x (%g), not %08x (%g): %s\n", i / 16, i % 16, n[i], (double)is, s[i], (double)was, WHAT);
      same = false;
      break;
    }
  }
  // Pages that one asked for the other did, too: TLBs remember what they were asked. And what's written in them is the same (also if
  // one wasn't there in the end).
  for (u32 i = 0; i < 2 * REACH && same; i++) {
    const bool write = i >= REACH;
    const u64 one = w_slow.reach.seen[write][i % REACH].page, other = w_fast.reach.seen[write][i % REACH].page;
    if (good_slow && (one != 0) != (other != 0)) {
      if (failures++ < 20)
        printf("page %llx is asked for by only one of them (%s): %s\n", (unsigned long long)(one + other - 1) * PAGE, one != 0 ? "the slow" : "the fast", WHAT);
      same = false;
    }
    if (write && one != 0 && one == other && memcmp(w_slow.reach.seen[1][i % REACH].at, w_fast.reach.seen[1][i % REACH].at, PAGE) != 0) {
      if (failures++ < 20) printf("page %llx isn't the same any more: %s\n", (unsigned long long)(one - 1) * PAGE, WHAT);
      same = false;
    }
  }
  if (!good_slow || !same) forget_pages();
#undef WHAT
}

// ---------------------------------------------------------------- at random

static const u16 USUAL[] = {199, 200, 192, 193, 233, 235, 320, 262, 256, 258, 194, 209, 211, 237, 132, 208, 270, 0, 133, 216, 217, 266, 128, 324, 326, 276, 325,
                            390, 391, 392, 393, 394, 395, 397, 409, 410, 417, 418, 419, 420, 2, 1, 203, 202, 215, 214, 131, 207, 269, 323, 137, 218, 136};
static void any_picture(struct picture *p) {
  *p = (struct picture){.samples = 1, .halign = below(4), .valign = 1 + below(3), .select = {4, 5, 6, 7}};
  static const u8 kinds[] = {TYPE_2D, TYPE_2D, TYPE_2D, TYPE_2D, TYPE_CUBE, TYPE_CUBE, TYPE_3D, TYPE_3D, TYPE_1D, TYPE_BUFFER};
  static const u8 tiles[] = {LINEAR, TILE4, TILE4, TILE4, TILE64, TILE64, TILE_X};
  p->type = kinds[below(COUNT(kinds))];
  p->tile = p->type == TYPE_BUFFER ? LINEAR : tiles[below(COUNT(tiles))];
  p->format = one_in(3) ? FORMATS[below(FORMATS_COUNT)].number : USUAL[below(COUNT(USUAL))];
  const u32 size = one_in(3) ? 1u << below(9) : 1 + below(one_in(2) ? 20 : 300);
  p->width = size;
  p->height = p->type == TYPE_CUBE || one_in(2) ? size : 1 + below(200);
  p->array = one_in(2);
  p->depth = p->type == TYPE_3D ? 1 + below(20) : p->array ? 1 + below(6) : 1;
  const u32 most_levels = 1 + log2_of(most(p->width, p->height));
  p->levels = one_in(2) ? 1 : 1 + below(most_levels);
  p->first_level = p->levels < most_levels && one_in(4) ? below(most_levels - p->levels + 1) : 0;
  p->first_layer = one_in(4) && p->type != TYPE_3D ? below(4) : 0;
  p->tail = one_in(2) ? 15 : p->levels > 2 ? 1 + below(p->levels + p->first_level) : 15;
  if (p->type == TYPE_2D && one_in(8)) {
    p->tile = TILE64;
    p->samples = 1u << (1 + below(4));
    p->interleaved = one_in(3);
    p->levels = 1;
    p->first_level = 0;
  }
  if (one_in(4))
    for (u32 i = 0; i < 4; i++) p->select[i] = (u8)(one_in(4) ? below(2) : 4 + below(4));
  if (one_in(6)) p->least_level = (float)below(2000) / 256;
  if (p->type == TYPE_BUFFER) p->width = 1 + below(5000);
  lay(p);
  // (What a driver gets wrong.)
  if (one_in(50)) p->pitch += below(64);
  if (one_in(50)) p->layer = below(64) * 4;
  const u64 tile = p->tile == TILE64 ? 65536 : p->tile == LINEAR ? 64 : 4096;
  p->base = (one_in(6) ? HOLES : TEXELS) + below(HOLES_SIZE) / tile * tile;
  if (one_in(60)) p->base += below(64);
}
static void any_filter(struct filter *f, union texel *border) {
  static const u8 filters[] = {0, 1, 1, 1, 2}, mips[] = {0, 1, 3, 3};
  *f = (struct filter){.mag = filters[below(COUNT(filters))], .min = filters[below(COUNT(filters))], .mip = mips[below(COUNT(mips))]};
  if (one_in(2)) f->mag = f->min;
  if (one_in(40)) f->min = below(8);
  for (u32 i = 0; i < 3; i++) f->wrap[i] = below(8);
  if (one_in(2)) f->wrap[1] = f->wrap[2] = f->wrap[0];
  f->shadow = below(8);
  f->reduces = one_in(10);
  f->reduction = below(4);
  f->texels = one_in(10);
  f->keeps_srgb = one_in(5);
  f->bias = one_in(3) ? between(-4, 4) : 0;
  f->low = one_in(3) ? between(0, 5) : 0;
  f->high = one_in(3) ? between(0, 9) : 14;
  f->aniso = below(8);
  static const float ordinary[] = {0, 1, 0.5f, -1, 3.25f};
  for (u32 i = 0; i < 4; i++) border->f[i] = ordinary[below(COUNT(ordinary))];
}
/** A plane of numbers over the pixels of so many lanes (four of each group of four lanes are a square), or anything at all. */
static void coordinates(float *to, float size, bool wild) {
  static const float SPECIAL[] = {0, -0.0f, 1, -1, 0.5f, NAN, INFINITY, -INFINITY, 1e9f, -1e9f, 3e38f, 99999, 100000, -100000, 1e-30f, -1e-30f, 1e-42f};
  const float a = between(-1.5f, 2.5f), dx = between(-1, 1) / size * (one_in(3) ? 8 : 1), dy = between(-1, 1) / size * (one_in(3) ? 30 : 1);
  const u32 how = below(4);
  for (u32 l = 0; l < 32; l++) {
    const u32 px = (l & 1) + l / 4 % 4 * 2, py = (l >> 1 & 1) + l / 16 * 2;
    float v = a + dx * (float)px + dy * (float)py;
    if (how == 1) v = ((float)(i32)(any() % 64) + (float)px + 0.5f) / size;
    if (how == 2) v = (rintf(a * size) + (float)below(513) / 512 + (float)px) / size;
    if (wild && one_in(3)) v = between(-3, 3);
    if (wild && one_in(12)) v = SPECIAL[below(COUNT(SPECIAL))];
    if (how == 2 && one_in(8)) v = nextafterf(v, one_in(2) ? 10 : -10);
    to[l] = v;
  }
}
static void any_asking(struct asking *a, const struct picture *p, const struct filter *f) {
  static const u8 usual[] = {0, 0, 0, 1, 2, 3, 4, 7, 7, 8, 16, 24, 24, 25, 26, 32};
  *a = (struct asking){0};
  do a->type = one_in(2) || p->type == TYPE_BUFFER ? usual[below(COUNT(usual))] : below(64);
  while (KINDS[a->type].name == NULL);
  if (p->type == TYPE_BUFFER && !one_in(20)) a->type = one_in(2) ? 7 : 26;
  static const u8 modes[] = {1, 1, 1, 2, 2, 5, 6};
  a->mode = modes[below(COUNT(modes))];
  const bool wide = a->mode == 2 || a->mode == 6;
  a->header = one_in(3);
  a->h2 = one_in(3) ? any() & 0x83ffff : one_in(2) ? (any() & 15) << 12 : 0;
  u32 n = 0;
  while (n < 12 && KINDS[a->type].parameters[n] != END) n++;
  a->given = one_in(200) ? n + 1 : one_in(3) && n > 0 ? 1 + below(n) : n;
  a->small_back = one_in(5);
  a->back = (a->small_back ? 1 : wide ? 2 : 1) * (one_in(4) ? 1 + below(4) : 4);
  a->lanes = one_in(3) ? any() : one_in(2) ? any() | any() : ONES;
  a->split = one_in(2) ? 1 + below(6) : 31;
  a->split = most(a->split, a->header);
  a->to = one_in(3) ? PAYLOAD : BACK;

  u32 head[16] = {0};
  for (u32 i = 0; i < 16; i++) head[i] = any();
  head[2] = a->h2;
  head[3] = SAMPLER_AT;
  if (a->header) put_register(a, 0, head);
  const u32 kind = KINDS[a->type].kind;
  const bool wild = one_in(3);
  for (u32 i = 0; i < n; i++) {
    const u32 name = KINDS[a->type].parameters[i];
    u32 v[32];
    float *const g = (float *)v;
    const float w = f->texels ? 1 : (float)p->width, h = f->texels ? 1 : (float)p->height, d = f->texels ? 1 : (float)p->depth;
    if (kind == FETCH || kind == ASK_SIZE) {
      const u32 past = one_in(3) ? 3 : 0, one = below(p->levels + 1);
      const bool mixed = one_in(4);
      for (u32 l = 0; l < 32; l++) {
        switch (name) {
        case U: v[l] = below(p->width + past) - (past > 0 && one_in(9)); break;
        case V: v[l] = below(p->height + past) - (past > 0 && one_in(9)); break;
        case R: v[l] = below(p->depth * (p->type == TYPE_CUBE ? 6 : 1) + past); break;
        case LOD: v[l] = mixed ? below(p->levels + past) : one; break;
        case SI: v[l] = below(p->samples + (past > 0)); break;
        default: v[l] = any();
        }
      }
    } else
      switch (name) {
      case U: coordinates(g, w, wild); break;
      case V: coordinates(g, h, wild); break;
      case R:
        coordinates(g, d, wild);
        if (p->type == TYPE_2D)
          for (u32 l = 0; l < 32; l++) g[l] *= (float)p->depth;
        break;
      case AI:
        for (u32 l = 0; l < 32; l++) g[l] = between(-1, (float)p->depth + 1);
        break;
      case BIAS:
      case LOD:
      case MLOD:
      case BIAS_OFF4:
      case BIAS_OFF6:
      case LOD_OFF4:
      case LOD_OFF6: {
        const float one = between(-2, (float)p->levels + 1);
        const bool mixed = one_in(2);
        for (u32 l = 0; l < 32; l++) {
          g[l] = mixed ? between(-2, (float)p->levels + 1) : one;
          if (wild && one_in(20)) g[l] = NAN;
          if (one_in(3)) v[l] = (v[l] & ~0xfffu) | (any() & 0xfff);
        }
        break;
      }
      case REF:
        for (u32 l = 0; l < 32; l++) g[l] = between(0, 1);
        break;
      case DUDX:
      case DUDY:
      case DVDX:
      case DVDY:
      case DRDX:
      case DRDY: {
        const float most_of = between(0, 9) / w;
        for (u32 l = 0; l < 32; l++) g[l] = between(-most_of, most_of);
        break;
      }
      default:
        for (u32 l = 0; l < 32; l++) v[l] = any();
      }
    put_parameter(a, i, v);
  }
}
static void at_random(u32 n) {
  for (u32 i = 0; i < n && failures < 20; i++) {
    struct picture p;
    struct filter f;
    union texel border;
    any_picture(&p);
    put_picture(&p);
    for (u32 k = 0; k < 6; k++) {
      any_filter(&f, &border);
      put_filter(&f, &border);
      for (u32 j = 0; j < 4; j++) {
        struct asking a;
        any_asking(&a, &p, &f);
        compare(&p, &f, &a, NULL);
      }
    }
  }
}

/** A number of any kind that somebody may write. */
static u32 any_number(void) {
  switch (below(8)) {
  case 0: return any();
  case 1: return below(70000);
  case 2: return -below(70000);
  case 3: return as_bits(between(-70000, 70000));
  case 4: return (u32[]){0x7fc00000, 0xffc12345, 0x7f812345, 0x7f800000, 0xff800000, 0x80000000, 0, 0x80000001}[below(8)];
  case 5: return as_bits((float)below(511) / 510);
  default: return as_bits(between(-0.5f, 1.5f));
  }
}
static void typed_at_random(u32 n) {
  // (Those that shaders write to most, and then any.)
  static const u16 often[] = {0, 1, 2, 131, 132, 135, 136, 192, 193, 194, 199, 200, 202, 203, 204, 205, 206, 208, 209, 211, 214, 215, 216, 320, 321, 322, 323, 262, 263, 256, 269, 270, 237};
  for (u32 i = 0; i < n && failures < 20; i++) {
    struct picture p;
    any_picture(&p);
    if (!one_in(8)) p.samples = 1, p.interleaved = false;
    if (one_in(2)) p.format = often[below(COUNT(often))];
    if (format_of(p.format) == NULL) continue;
    p.pitch = p.layer = 0;
    lay(&p);
    if (one_in(30)) p.pitch += below(64);
    put_picture(&p);
    const bool there = format_of(p.format) != NULL;
    for (u32 k = 0; k < 16 && there; k++) {
      const u32 op = one_in(12) ? 8 + below(19) : one_in(2) ? 6 : 2, width = one_in(2) ? 16 : 32, parts = op == 6 || op == 2 ? 15 : 1;
      struct typing a = {.op = op, .mask = one_in(3) ? 1 + below(15) : parts, .width = width, .given = one_in(6) ? 1 + below(4) : 3, .lanes = one_in(2) ? ONES : any()};
      a.split = one_in(2) ? 1 + below(12) : 31;
      a.to = one_in(3) ? PAYLOAD : BACK;
      a.back = op == 6 || one_in(9) ? 0 : (op == 2 ? (u32)__builtin_popcount(a.mask) : 1) * width / 16;
      const u32 past = one_in(3) ? 3 : 0, x0 = below(p.width), y0 = below(p.height), z0 = below(p.depth);
      const bool square = one_in(2), as_1d = p.type == TYPE_1D;
      // (Atomics' data are two, a value for each of their registers, which are what's in them anyway.)
      for (u32 g = 0; g < 8 * width / 16; g++) {
        u32 v[16];
        const u32 which = g / (width / 16), from = g % (width / 16) * 16;
        for (u32 l = 0; l < 16; l++) {
          const u32 at = from + l;
          if (which >= a.given) v[l] = any_number();
          else if (which == 0) v[l] = square ? x0 + at % 4 : below(p.width + past);
          else if (which == 1) v[l] = as_1d ? below(p.depth + past) : square ? y0 + at / 4 : below(p.height + past);
          else v[l] = square ? z0 : below(p.depth * (p.type == TYPE_CUBE ? 6 : 1) + past);
          if (which < a.given && past > 0 && one_in(40)) v[l] = any();
        }
        memcpy(t_slow.grf[g < a.split ? PAYLOAD + g : SECOND + g - a.split], v, GRF_BYTES);
      }
      compare(&p, NULL, NULL, &a);
    }
  }
  memory_compare();
}

/** Compressed blocks, all of one at once against one texel after the other. */
static void blocks(u32 n) {
  for (u32 i = 0; i < FORMATS_COUNT; i++) {
    const struct format *f = &FORMATS[i];
    if (f->codec == PLAIN || f->codec > BC6_7) continue;
    for (u32 k = 0; k < n && failures < 20; k++) {
      u32 b[4] = {any(), any(), any(), any()};
      // (Every mode of the last two as often as any; and ends that are the same, or the other way round.)
      if (f->codec == BC6_7 && f->c[0].type == CH_UN) b[0] = (b[0] | 1) << below(9);
      if (f->codec < BC6_7 && one_in(4)) b[0] = (b[0] & 0xffff) * 0x10001, b[2] = (b[2] & 0xffff) * 0x10001;
      union texel all[16], one;
      block_decode_all(f, (const u8 *)b, all);
      for (u32 t = 0; t < 16; t++) {
        block_decode(f, (const u8 *)b, t % 4, t / 4, &one);
        if (memcmp(&all[t], &one, sizeof one) != 0 && failures++ < 20)
          printf("%s %08x %08x %08x %08x: texel %u is %g %g %g %g, not %g %g %g %g\n", f->name, b[0], b[1], b[2], b[3], t, (double)all[t].f[0], (double)all[t].f[1],
                 (double)all[t].f[2], (double)all[t].f[3], (double)one.f[0], (double)one.f[1], (double)one.f[2], (double)one.f[3]);
      }
    }
  }
}

/**
 * What's noted of compression is of 256 bytes, and what isn't read of a page isn't to be told of: each page's first ones are compressed here, and only
 * its other half is asked for, by both ways, of the sampler and of typed messages.
 */
static void bytes_used(void) {
  struct picture p = {.type = TYPE_2D, .tile = LINEAR, .format = 199, .width = 1024, .height = 64, .depth = 1, .levels = 1, .samples = 1, .tail = 15,
                      .halign = 1, .valign = 1, .select = {4, 5, 6, 7}, .base = TEXELS};
  lay(&p);
  put_picture(&p);
  static const char *const NAMES[5] = {"the nearest texel", "four texels", "a texel by its number", "a typed read", "a typed write"};
  for (u32 k = 0; k < 10; k++) {
    const u32 what = k / 2;
    const bool quickly = k % 2, typed = what > 2;
    const struct filter f = {.min = what, .mag = what, .wrap = {2, 2, 2}, .high = 14};
    if (what < 2) put_filter(&f, &(union texel){{0, 0, 0, 1}});
    struct thread *const t = quickly ? &t_fast : &t_slow;
    for (u32 l = 0; l < 16; l++) {
      const u32 column = 600 + l * 20, row = l * 3;
      const u32 at[2] = {what < 2 ? as_bits((float)column / 1024) : column, what < 2 ? as_bits((float)row / 64) : row};
      for (u32 g = 0; g < 8; g++) memcpy(t->grf[PAYLOAD + g] + l * 4, g < 2 ? &at[g] : &(u32){0}, 4);
    }
    const struct asking a = {.type = what < 2 ? 0 : 26, .mode = 1, .given = 2, .back = 4, .lanes = 0xffff, .split = 31, .to = BACK};
    const struct typing b = {.op = what == 3 ? 2 : 6, .mask = 15, .width = 16, .given = 3, .back = what == 3 ? 4 : 0, .lanes = 0xffff, .split = 31, .to = BACK};
    const struct message m = typed ? typed_of(t, &b) : message_of(t, &a);
    for (u32 at = 0; at < 64 * PAGE; at += PAGE) vram_compressed(c, (quickly ? FAST_TEXELS : SLOW_TEXELS) + (u64)(at / PAGE * 2557u % (TEXELS_SIZE / PAGE)) * PAGE, 256, true);
    tlb_forget(c, ONES, 0, ~0ull);
    forget_pages();
    free(what_was_said());
    const bool good = (typed ? quickly ? typed_message : typed_slow : quickly ? sampler_message : sampler_slow)(c, t, &m);
    char *const words = what_was_said();
    if ((!good || words[0] != 0) && failures++ < 20) printf("%s, the %s way: %s\n", NAMES[what], quickly ? "fast" : "slow", good ? words : "it doesn't go");
    free(words);
  }
  for (u32 at = 0; at < TEXELS_SIZE; at += PAGE) vram_compressed(c, SLOW_TEXELS + at, PAGE, false), vram_compressed(c, FAST_TEXELS + at, PAGE, false);
  forget_pages();
}

// ---------------------------------------------------------------- how fast

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
/** Counts what this process does: cycles, or instructions. -1: it can't be. */
static int counter(u64 what) {
  struct perf_event_attr a = {.type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = what};
  a.exclude_kernel = a.exclude_hv = 1;
  return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
}
static double counted(int f) {
  u64 n = 0;
  return f >= 0 && read(f, &n, 8) == 8 ? (double)n : 0;
}
/** Squares of pixels over a picture, whose texels are so many times as large as its. Or only whether each of these goes eight lanes at a time. */
static void speed(const char *only, bool timed) {
  static const struct {
    const char *name;
    u32 format;
    enum surface_type type;
    enum tile_mode tile;
    u32 size, levels, min, mag, mip, wrap, message;
    float scale, turn, move;
  } ALL[] = {
      {"window 1:1", 192, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 1, 0, 0},
      {"window 1:1, linear", 192, TYPE_2D, LINEAR, 1024, 1, 1, 1, 0, 2, 0, 1, 0, 0},
      {"window 1:1, nearest", 192, TYPE_2D, TILE4, 1024, 1, 0, 0, 0, 2, 0, 1, 0, 0},
      {"window between texels", 192, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 1, 0, 0.3f},
      {"glyphs R8 nearest", 320, TYPE_2D, TILE4, 512, 1, 0, 0, 0, 2, 0, 1, 0, 0},
      {"RGBA8 bilinear", 199, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 0, 0, 0.7f, 0.3f, 0.1f},
      {"RGBA8 bilinear Tile64", 199, TYPE_2D, TILE64, 1024, 1, 1, 1, 0, 0, 0, 0.7f, 0.3f, 0.1f},
      {"RGBA8 mirrored", 199, TYPE_2D, TILE4, 1000, 1, 1, 1, 0, 1, 0, 2.7f, 0.3f, 0.1f},
      {"RGBA8 trilinear", 199, TYPE_2D, TILE4, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"sRGB trilinear", 200, TYPE_2D, TILE4, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"sRGB anisotropic", 200, TYPE_2D, TILE4, 1024, 11, 2, 2, 3, 0, 0, 1.7f, 3, 0.1f},
      {"BC1 trilinear", 390, TYPE_2D, TILE4, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"BC3 trilinear", 392, TYPE_2D, TILE4, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"BC5 trilinear", 394, TYPE_2D, TILE4, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"BC7 sRGB trilinear", 419, TYPE_2D, TILE64, 1024, 11, 1, 1, 3, 0, 0, 1.7f, 0.3f, 0.1f},
      {"RGBA16F bilinear", 132, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 0.7f, 0.3f, 0.1f},
      {"RGBA16F blurred", 132, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 1, 0, 0.3f},
      {"RGBA16F enlarged", 132, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 0.5f, 0, 0.3f},
      {"R11G11B10F bilinear", 211, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 0, 0.5f, 0, 0.1f},
      {"shadow D32 bilinear", 216, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 4, 25, 1.7f, 0.3f, 0.1f},
      {"cube RGBA8 bilinear", 199, TYPE_CUBE, TILE4, 512, 1, 1, 1, 0, 2, 0, 0.7f, 0.3f, 0.1f},
      {"cube RGBA8 trilinear", 199, TYPE_CUBE, TILE4, 512, 10, 1, 1, 3, 2, 0, 1.7f, 0.3f, 0.1f},
      {"3D RGBA8 linear", 199, TYPE_3D, TILE64, 64, 1, 1, 1, 0, 0, 24, 1.3f, 0.3f, 0.1f},
      {"gather4 R8", 320, TYPE_2D, TILE4, 1024, 1, 1, 1, 0, 2, 8, 1, 0, 0},
      {"size", 132, TYPE_2D, TILE4, 1024, 1, 0, 0, 0, 0, 10, 1, 0, 0},
      {"planes of samples", 192, TYPE_2D, TILE64, 512, 1, 0, 0, 0, 0, 29, 1, 0, 0},
      {"fetch 4 samples RGBA8", 192, TYPE_2D, TILE64, 512, 1, 0, 0, 0, 0, 28, 1, 0, 0},
      {"fetch RGBA32F", 0, TYPE_2D, TILE4, 512, 1, 0, 0, 0, 0, 26, 1, 0, 0},
      {"fetch RGBA16F", 132, TYPE_2D, TILE4, 1024, 1, 0, 0, 0, 0, 26, 1, 0, 0},
      {"fetch buffer RGBA32F", 0, TYPE_BUFFER, LINEAR, 65536, 1, 0, 0, 0, 0, 7, 1, 0, 0},
  };
  const int counters[2] = {timed ? counter(PERF_COUNT_HW_CPU_CYCLES) : -1, timed ? counter(PERF_COUNT_HW_INSTRUCTIONS) : -1};
  if (timed) {
    printf("%-24s %21s %21s %21s\n%-24s", "", "ns", "cycles", "instructions", "");
    for (u32 i = 0; i < 3; i++) printf(" %10s %10s", "slow", "fast");
    putchar('\n');
  }
  for (u32 i = 0; i < COUNT(ALL); i++) {
    if (only != NULL && strncmp(ALL[i].name, only, strlen(only)) != 0) continue;
    struct picture p = {.type = ALL[i].type, .tile = ALL[i].tile, .format = ALL[i].format, .width = ALL[i].size, .height = ALL[i].size, .levels = ALL[i].levels,
                        .samples = ALL[i].message == 28 || ALL[i].message == 29 ? 4 : 1, .tail = 15, .halign = 1, .valign = 1, .select = {4, 5, 6, 7}, .base = TEXELS};
    p.depth = p.type == TYPE_3D ? 64 : 1;
    if (p.type == TYPE_BUFFER) p.height = 1;
    lay(&p);
    put_picture(&p);
    const struct filter f = {.min = ALL[i].min, .mag = ALL[i].mag, .mip = ALL[i].mip, .wrap = {ALL[i].wrap, ALL[i].wrap, ALL[i].wrap}, .shadow = 1,
                             .high = 14, .aniso = 7};
    put_filter(&f, &(union texel){{0, 0, 0, 1}});
    const struct message_kind *k = &KINDS[ALL[i].message];
    struct asking a = {.type = ALL[i].message, .mode = 1, .back = 4, .lanes = ONES, .split = 31, .to = BACK};
    while (k->parameters[a.given] != END && k->parameters[a.given] != AI) a.given++;
    enum { MANY = 1024 };
    // The messages, made before.
    static u8 payload[MANY][PARAMETERS * GRF_BYTES];
    for (u32 n = 0; n < MANY; n++) {
      float v[PARAMETERS][32];
      const float s = ALL[i].scale / (float)p.width;
      for (u32 l = 0; l < 16; l++) {
        const float px = (float)(n % 64 * 8 + (l & 1) + l / 4 * 2) + 0.5f, py = (float)(n / 64 * 2 + (l >> 1 & 1)) + 0.5f;
        for (u32 g = 0; g < a.given; g++) {
          float is = 0;
          const u32 name = k->parameters[g];
          if (name == U) is = (px + py * ALL[i].turn + ALL[i].move) * s;
          if (name == V) is = (py - px * (ALL[i].turn > 1 ? 0.1f : ALL[i].turn) + ALL[i].move) * s;
          if (name == R) is = (px * 0.2f + py) * s;
          if (name == REF) is = 0.4f;
          if (p.type == TYPE_CUBE && name == U) is = 1;
          if (p.type == TYPE_CUBE && name == V) is = 2 * (px + py * ALL[i].turn) * s - 0.9f;
          if (p.type == TYPE_CUBE && name == R) is = 2 * (py + 200) * s - 0.9f;
          v[g][l] = is;
          if (k->kind == FETCH || k->kind == ASK_SIZE) v[g][l] = as_float(name == SI ? n % 4 : name == U ? (p.type == TYPE_BUFFER ? (n * 16 + l) % 65536 : (u32)px) : name == V ? (u32)py : 0);
        }
      }
      for (u32 g = 0; g < a.given; g++) memcpy(payload[n] + g * GRF_BYTES, v[g], GRF_BYTES);
    }
    if (!timed) {
      struct message m = message_of(&t_fast, &a);
      m.from[0] = payload[0];
      bool good = false;
      const struct surface *s = surface_by(&w_fast, &shader, &m, 0, "the test");
      if (s == NULL || !sampler_lanes(c, &t_fast, &m, s, &good) || !good) failures++, printf("%s isn't done eight lanes at a time\n", ALL[i].name);
      continue;
    }
    double best[3][2] = {{1e18, 1e18}, {1e18, 1e18}, {1e18, 1e18}};
    for (u32 way = 0; way < 2; way++) {
      struct thread *t = way == 0 ? &t_slow : &t_fast;
      struct message m = message_of(t, &a);
      for (u32 turn = 0; turn < (way == 0 ? 5 : 1000); turn++) {
        const double began[3] = {now(), counted(counters[0]), counted(counters[1])};
        for (u32 n = 0; n < MANY; n++) {
          m.from[0] = payload[n];
          if (!(way == 0 ? sampler_slow : sampler_message)(c, t, &m)) printf("%s doesn't go\n", ALL[i].name);
        }
        const double ended[3] = {now(), counted(counters[0]), counted(counters[1])};
        for (u32 e = 0; e < 3; e++) best[e][way] = fmin(best[e][way], (ended[e] - began[e]) / MANY);
      }
    }
    printf("%-24s", ALL[i].name);
    for (u32 e = 0; e < 3; e++) printf(" %10.0f %10.0f", best[e][0], best[e][1]);
    putchar('\n');
  }
}

int main(int n, char **args) {
  const bool fast = n >= 2 && strcmp(args[1], "speed") == 0;
  card_new(c);
  memory(&x, SLOW_TEXELS, !fast);
  memory(&x_fast, FAST_TEXELS, !fast);
  memcpy(vram(c, FAST_TEXELS, TEXELS_SIZE, "the test"), vram(c, SLOW_TEXELS, TEXELS_SIZE, "the test"), TEXELS_SIZE);
  x_fast.c = c;
  x_fast.job.engine = RCS0;
  x_fast.job.who = "rcs0";
  x.c = c;
  x.job.engine = RCS0;
  x.job.who = "rcs0";
  shader = (struct shader){.kind = "pixel shader", .surfaces = STATES, .bindless = STATES, .binding_table = STATES + TABLE_AT, .samplers = STATES + SAMPLER_AT,
                           .dynamic = STATES, .slots = 1};
  *(u32 *)(void *)(states + TABLE_AT) = SURFACE_AT;
  w_slow = (struct worker){.x = &x, .surfaces = calloc(1, sizeof(struct surfaces))};
  w_fast = (struct worker){.x = &x_fast, .surfaces = calloc(1, sizeof(struct surfaces))};
  user_slow = (struct user){&w_slow, &shader};
  user_fast = (struct user){&w_fast, &shader};
  t_slow.of = &user_slow;
  t_fast.of = &user_fast;
  t_slow.job = &x.job;
  t_fast.job = &x_fast.job;
  t_slow.kind = t_fast.kind = "pixel shader";
  forget_pages();
  if (fast) {
    speed(n > 2 ? args[2] : NULL, true);
    return 0;
  }
  if (getenv("SAMPLER_SEED") != NULL) seed = strtoull(getenv("SAMPLER_SEED"), NULL, 0) * 0x9e3779b97f4a7c15u | 1;
  FILE *const was = stderr;
  stderr = open_memstream(&said, &said_n);
  if (__builtin_cpu_supports("x86-64-v3")) speed(NULL, false), forget_pages();
  bytes_used();
  blocks(2000);
  at_random(n >= 2 ? (u32)atoi(args[1]) : 4000);
  typed_at_random(n >= 2 ? (u32)atoi(args[1]) : 4000);
  fclose(stderr);
  stderr = was;
  printf("sampler: %d failed, %llu numbers that are none are others\n", failures, (unsigned long long)nans);
  return failures == 0 ? 0 : 1;
}
