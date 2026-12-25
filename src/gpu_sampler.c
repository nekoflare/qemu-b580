// Messages to the sampler on the host's GPU: which there are, and a pipeline
// for each kind of them. A kind is the message's type, how wide it is, and
// whether its numbers are halves; what filters, formats and tiles there are is
// looked up by the shader. So there are few, and each is some hundred
// milliseconds of the driver's compiler, once.
#include "gpu_sampler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const u32 WORDS[] = {
#include "gpu/sampler.h"
};
enum { KINDS_MOST = 64, NONE = 255 };
struct gpu_samplers {
  struct gpu_device *d;
  struct {
    u32 what[5];
    struct gpu_pipeline *pipeline;
  } kind[KINDS_MOST];
  u32 n;
};
/** Types that sampler.comp has: all but questions for the lod (9), samples (11) and the MCS (29), and gathers with offsets of their own. */
static bool has_kind(u32 type) {
  static const u64 THERE = 0x1e5ff | BIT64(24) | BIT64(25) | BIT64(26) | BIT64(28) | BIT64(30) | BIT64(31) | BIT64(32) | BIT64(56);
  return type < 64 && (THERE >> type & 1) != 0;
}

struct gpu_samplers *gpu_samplers_new(struct gpu_device *d) {
  struct gpu_samplers *const a = calloc(1, sizeof *a);
  if (a != NULL) a->d = d;
  return a;
}
void gpu_samplers_free(struct gpu_samplers *a) {
  if (a == NULL) return;
  for (u32 n = 0; n < a->n; n++) gpu_pipeline_free(a->d, a->kind[n].pipeline);
  free(a);
}
static struct gpu_pipeline *pipeline_of(struct gpu_samplers *a, const u32 what[5]) {
  for (u32 n = 0; n < a->n; n++)
    if (memcmp(a->kind[n].what, what, sizeof a->kind[n].what) == 0) return a->kind[n].pipeline;
  if (a->n == KINDS_MOST) return NULL;
  memcpy(a->kind[a->n].what, what, sizeof a->kind[a->n].what);
  struct gpu_pipeline *const p = a->kind[a->n++].pipeline = gpu_pipeline_new(a->d, WORDS, COUNT(WORDS), 0, what, 5);
  char name[64];
  snprintf(name, sizeof name, "sampler: type %u, mode %u, %u lanes", what[1], what[2], what[0]);
  gpu_name(a->d, p, name);
  return p;
}

/** Which of the registers that are there is that one; NONE: it isn't. */
static u8 place_of(const u64 kept[4], u32 grf) {
  if (grf >= 256 || (kept[grf / 64] >> grf % 64 & 1) == 0) return NONE;
  u32 n = (u32)__builtin_popcountll(kept[grf / 64] & (BIT64(grf % 64) - 1));
  for (u32 i = 0; i < grf / 64; i++) n += (u32)__builtin_popcountll(kept[i]);
  return n < NONE ? (u8)n : NONE;
}
struct gpu_pipeline *gpu_sampling_of(struct gpu_samplers *a, const struct gpu_message *m, const u64 kept[4], struct gpu_sampling *to) {
  const u32 d = m->descriptor, type = FIELD(d, 16, 12) | (d >> 31) << 5, mode = FIELD(d, 18, 17) | (d >> 29 & 1) << 2;
  const bool small = mode >= 5, wide = mode == 2 || mode == 6, header = d >> 19 & 1, half_back = d >> 30 & 1;
  if (!m->fixed || !has_kind(type) || (mode != 1 && mode != 2 && mode != 5 && mode != 6)) return NULL;
  // (Offsets as halves: sampler.c has none then, and what the card has isn't known.)
  if (small && (type == 32 || type == 56)) return NULL;
  if (m->lanes > (wide ? 32 : 16) || m->first + m->lanes > 32) return NULL;
  const u32 grfs = small || !wide ? 1 : 2, given = m->many + m->more, back = m->back / (half_back || !wide ? 1 : 2);
  *to = (struct gpu_sampling){.ip = m->ip, .next = m->next, .descriptor = d, .extended = m->extended, .header = NONE};
  if (given < header + grfs || given > header + sizeof to->given) return NULL;
  to->count = (given - header) / grfs;
  for (int i = 0; i < 4; i++) to->kept += (u32)__builtin_popcountll(kept[i]);
  memset(to->given, NONE, sizeof to->given);
  memset(to->answer, NONE, sizeof to->answer);
  for (u32 n = 0; n < given; n++) {
    const u8 place = place_of(kept, n < m->many ? m->from[0] + n : m->from[1] + (n - m->many));
    if (place == NONE) return NULL;
    if (n < header) to->header = place;
    else to->given[n - header] = place;
  }
  // (What nobody wants of the answer isn't among them.)
  for (u32 n = 0; n < (back < 4 ? back : 4) * (half_back || !wide ? 1 : 2) && m->answers; n++) to->answer[n] = place_of(kept, m->to + n);
  to->flags = (m->bindless ? SAMPLING_WHOLE : 0) | (m->in_a0 ? SAMPLING_IN_A0 : 0) | (header ? SAMPLING_HEADER : 0) | (m->predicated ? SAMPLING_PREDICATED : 0) |
              (m->inverse ? SAMPLING_INVERSE : 0) | (m->no_mask ? SAMPLING_NO_MASK : 0) | (u32)m->flag << 8 | (u32)m->first << 16 | (u32)m->lanes << 24;
  const u32 what[5] = {wide ? 32 : 16, type, mode, half_back, gpu_device_can(a->d)->cpu};
  return pipeline_of(a, what);
}
