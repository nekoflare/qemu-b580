// What the sampler's files share.
//
//   sampler.c        messages, and what comes of them a lane after the other:
//                    this one is right
//   sampler_lanes.c  the same for eight lanes at once, for what's usual, which
//                    has to come to the same (tests/sampler.c)
#pragma once
#include "render.h"

/** What a parameter is. (Some share a word: with a level or bias in its upper bits, offsets or a layer are in the lower ones.) */
enum parameter {
  END,
  U,
  V,
  R,
  AI,
  BIAS,
  LOD,
  MLOD,
  REF,
  DUDX,
  DUDY,
  DVDX,
  DVDY,
  DRDX,
  DRDY,
  OFFUVR4,
  OFFUV6,
  OFFUVR6,
  BIAS_OFF4,
  BIAS_OFF6,
  LOD_OFF4,
  LOD_OFF6,
  OFF4_R,
  OFF6_R,
  MLOD_R,
  SI,
  MCS,
  PARAMETERS,
};
enum work { SAMPLE, FETCH, GATHER, ASK_LOD, ASK_SIZE, ASK_SAMPLES, ASK_MCS };
/** implicit: the level comes of how coordinates change from a pixel to the next; zero: it's 0; compares: with REF. */
struct message_kind {
  const char *name;
  u8 kind;
  bool implicit, compares;
  u8 parameters[12];
};
/** By their numbers; no name: there's none. */
extern const struct message_kind KINDS[64];

/** A sampler's state, taken apart. */
struct sampler {
  u8 min, mag, mip, wrap[3], shadow, reduction;
  bool reduces, texels, skips_srgb, cube_programmed;
  float bias, low, high;
  u32 most_probes;
  union texel border;
};

/** Of a message's descriptor: its number in KINDS, and how wide it is: 16 or 32 lanes (1, 2), or the same with halves (5, 6). */
#define SAMPLER_TYPE(d) (FIELD(d, 16, 12) | (d) >> 31 << 5)
#define SAMPLER_MODE(d) (FIELD(d, 18, 17) | ((d) >> 29 & 1) << 2)

/** Reads a sampler's state, and its border's color if that's asked for. false: a fault. */
bool sampler_of(struct worker *w, const struct shader *s, u64 at, struct sampler *to);
/** Whether what's read of a texture that was drawn to is what was drawn: asked once in a draw. */
void sampler_look_stale(struct worker *w, const struct thread *t, const struct surface *s, const char *what);
static inline void sampler_stale(struct worker *w, const struct thread *t, const struct surface *s, const char *what) {
  if (read_once(w, s, s->type == TYPE_3D ? 0 : s->first_layer, s->first_level)) sampler_look_stale(w, t, s, what);
}
/** A coordinate of a texel that's outside of a picture; -1: the border's there. */
i32 sampler_wrapped(u32 mode, i32 x, i32 n);
/** Where a texel beside a cube's face is: on another one. n: how large they are. */
void sampler_around(i32 n, i32 *x, i32 *y, i32 *layer);

/** Every message there is. false: a fault, or it can't be, both said. */
bool sampler_slow(struct card *c, struct thread *t, const struct message *m);
/** A lane after the other, of a surface that was looked for already. NULL: there's none. */
bool sampler_one_by_one(struct card *c, struct thread *t, const struct message *m, const struct surface *s);
/** Eight lanes at once, for x86-64 CPUs with AVX2, FMA and halves (x86-64-v3). false: that's nothing for it; else `good` has what the others give. */
bool sampler_lanes(struct card *c, struct thread *t, const struct message *m, const struct surface *s, bool *good);
