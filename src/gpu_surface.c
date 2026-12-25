// The guest's surfaces for shaders on the host's GPU. Their states are taken
// apart here, by surface.c, as for the CPU's sampler, and where levels lie is
// worked out; the GPU finds them by the address of the state. One that nobody
// asked for yet isn't there: the thread stops, and it is for the next.
//
// What the CPU would say a word about stays the CPU's: a state that's wrong, a
// texture that was drawn to and not flushed. So do formats that sampler.comp
// doesn't have.
//
// Programs that do their messages to the sampler themselves were made for some
// kind of surface (struct gpu_texture), and have the rest of it by its slot in
// the binding table (struct gpu_bound).
#include "gpu_surface.h"
#include "gpu_image.h"
#include "gpu_table.h"
#include "gpu_text.h"
#include "sampler.h"
#include <stdlib.h>

#define SAME(a, b) _Static_assert((int)(a) == (int)(b), "gpu.h has what render.h has")
SAME(TEXTURE_2D, TYPE_2D);
SAME(TEXTURE_BUFFER, TYPE_BUFFER);
SAME(TEXTURE_NONE, TYPE_NULL);
SAME(OF_UNORM, CH_UN);
SAME(OF_SNORM, CH_SN);
SAME(OF_FLOAT, CH_SF);
SAME(OF_SMALL_FLOAT, CH_UF);
SAME(OF_UINT, CH_UI);
SAME(OF_SINT, CH_SI);
SAME(OF_USCALED, CH_US);
SAME(OF_SSCALED, CH_SS);
SAME(OF_FIXED, CH_SX);
SAME(GPU_LEVELS, LEVELS);

enum { SURFACES = 1024, SLOTS = 4096, GONE = 1 };
struct gpu_slot {
  u64 state, surface;
};
struct gpu_surfaces {
  struct gpu_device *d;
  struct space space;
  /** The states, their words, and what was made of them. */
  struct {
    u64 state;
    u32 words[16], slot;
    struct surface s;
    /** For programs: all of it but where its regions are. How far it goes from `begins` on (0: too far), and enum gpu_texture_flags that say how
     *  it lies. */
    struct gpu_bound bound;
    u32 reach, lies;
    struct gpu_surface made;
  } one[SURFACES];
  u32 n;
  struct gpu_slot slots[SLOTS];
  struct gpu_buffer there, slots_there;
  /** struct gpu_bound[GPU_BOUND], and then their lists of regions. */
  struct gpu_buffer bound;
  struct gpu_images *images;
};
enum { BOUND_BYTES = 256 * 1024, LISTS = BOUND_BYTES / 8 - GPU_BOUND * (u32)sizeof(struct gpu_bound) / 8 };

struct gpu_surfaces *gpu_surfaces_new(struct card *c, struct gpu_device *d) {
  struct gpu_surfaces *const a = calloc(1, sizeof *a);
  if (a == NULL) return NULL;
  a->d = d;
  if (gpu_buffer_new(d, &a->there, SURFACES * sizeof(struct gpu_surface), GPU_NEAR) && gpu_buffer_new(d, &a->slots_there, sizeof a->slots, GPU_NEAR) &&
      gpu_buffer_new(d, &a->bound, BOUND_BYTES, GPU_NEAR) && (a->images = gpu_images_new(c, d)) != NULL) {
    memset(a->slots_there.map, 0, sizeof a->slots);
    return a;
  }
  gpu_surfaces_free(a);
  return NULL;
}
void gpu_surfaces_free(struct gpu_surfaces *a) {
  if (a == NULL) return;
  gpu_buffer_free(a->d, &a->there);
  gpu_buffer_free(a->d, &a->slots_there);
  gpu_buffer_free(a->d, &a->bound);
  gpu_images_free(a->images);
  free(a);
}
static void slot_out(struct gpu_surfaces *a, u32 slot) { memcpy((struct gpu_slot *)a->slots_there.map + slot, &a->slots[slot], sizeof a->slots[0]); }

/** A letter's bits in a tiling's pattern, as struct gpu_surface has them. */
static void runs_of(const char *bits, char letter, u32 *to, u32 most) {
  u32 n = 0, up = ONES;
  for (u32 at = 0, nth = 0; bits[at] != 0; at++) {
    if (bits[at] != letter) continue;
    if (at - nth != up) {
      up = at - nth;
      if (n == most) bug("a tiling's bits lie in too many places");
      to[n++] = up << 16;
    }
    to[n - 1] |= BIT(at);
    nth++;
  }
}
/** false: the CPU's to read. */
static bool made(const struct surface *s, struct gpu_surface *to) {
  *to = (struct gpu_surface){.type = (u32)s->type};
  if (s->type == TYPE_NULL) return true;
  const struct format *const f = s->format;
  // (R9G9B9E5 is no channels; BC6, BC7 and those after them have no function there.)
  if (f == NULL || s->type == TYPE_SCRATCH || f->codec > BC5 || s->bytes == 0 || s->bytes > 16 || f->number == 237) return false;
  *to = (struct gpu_surface){.base = s->base, .width = s->width, .height = s->height, .depth = s->depth, .layers = s->layers, .first_layer = s->first_layer,
                             .first_level = s->first_level, .levels = s->levels, .bytes = s->bytes, .pitch = s->pitch, .layer = s->layer, .type = (u32)s->type,
                             .least_level = s->least_level, .samples = s->samples};
  to->flags = (s->floats ? SURFACE_FLOATS : 0) | (f->srgb ? SURFACE_SRGB : 0) | (s->array ? SURFACE_ARRAY : 0) | (s->plain ? SURFACE_PLAIN : 0) |
              (s->interleaved ? SURFACE_INTERLEAVED : 0) | (strncmp(f->name, "DXT1", 4) == 0 ? SURFACE_OPAQUE : 0) | (u32)f->codec << 8 | (u32)f->spread << 12;
  for (int i = 0; i < 4; i++) {
    if (f->c[i].bits > 32) return false;
    to->channel[i] = f->c[i].type | (u32)f->c[i].at << 4 | (u32)f->c[i].bits << 12;
    to->select |= (u32)s->select[i] << 8 * i;
  }
  if (s->type == TYPE_BUFFER) return true;
  if (s->tiling != NULL) {
    runs_of(s->tiling->bits, 'u', to->u, COUNT(to->u));
    runs_of(s->tiling->bits, 'v', to->v, COUNT(to->v));
    runs_of(s->tiling->bits, s->tiling->r != 0 ? 'r' : 's', to->w, COUNT(to->w));
    to->bits = s->tiling->u | (u32)s->tiling->v << 5 | (u32)s->tiling->r << 10 | (u32)s->tiling->s << 15;
  }
  for (u32 l = 0; l < LEVELS; l++) {
    if (s->at[l].x > 0xffff || s->at[l].y > 0xffff) return false;
    to->at[l] = s->at[l].x | s->at[l].y << 16;
    to->z[l] = s->at[l].z;
  }
  return true;
}

/** Where all of its levels are, for programs that read it themselves. */
static void lay(const struct surface *s, struct gpu_bound *to, u32 *reach, u32 *lies) {
  *to = (struct gpu_bound){.begins = s->base & ~(2 * MIB - 1ull), .levels = s->levels, .layers = s->layers, .layer = s->layer};
  *reach = 0;
  *lies = TEXTURE_STRAIGHT | TEXTURE_POWERS;
  const u64 from = s->base - to->begins;
  if (s->type == TYPE_NULL) to->levels = 1;
  if (s->type == TYPE_BUFFER) {
    to->levels = 1;
    to->pitch = s->pitch;
    to->level[0] = (typeof(to->level[0])){(u32)from, s->width, 1, 0};
    const u64 end = from + (u64)(s->width - 1) * s->pitch + s->bytes;
    if (end < BIT64(32) - 4 * MIB) *reach = (u32)end;
  }
  if (s->type != TYPE_2D || s->bytes == 0) return;
  const struct tiling *const t = s->tiling;
  const u32 u = t != NULL ? t->u : 0, v = t != NULL ? t->v : 0, all = t != NULL ? u + v + t->r + t->s : 0;
  // (Rows of tiles, or of texels.)
  const u64 pitch = t != NULL ? (u64)s->pitch << (all - u) : s->pitch;
  u64 last = 0;
  if (pitch >= BIT64(32)) return;
  to->pitch = (u32)pitch;
  for (u32 l = 0; l < s->levels; l++) {
    const u32 n = s->first_level + l, w = minified(s->width, n), h = minified(s->height, n), across = s->format->across, down = s->format->down;
    const u64 x = (u64)s->at[n].x * s->bytes, y = s->at[n].y + (u64)s->first_layer * s->layer;
    const u32 in = t != NULL ? (u32)(x & (BIT64(u) - 1)) / s->bytes : 0, below = t != NULL ? (u32)(y & (BIT64(v) - 1)) : 0;
    const u64 at = from + (y >> v) * pitch + (t != NULL ? x >> u << all : x);
    // All of the tiles its last texel of the last layer is among.
    const u64 end_y = below + (u64)(s->layers - 1) * s->layer + (h + down - 1) / down, end_x = (in + (w + across - 1) / across) * (u64)s->bytes;
    const u64 end = at + (((end_y + BIT64(v) - 1) >> v) - 1) * pitch + (t != NULL ? (end_x + BIT64(u) - 1) >> u << all : end_x);
    if (end > last) last = end;
    to->level[l] = (typeof(to->level[0])){(u32)at, w, h, in | below << 16};
    if (in != 0 || below != 0) *lies &= ~(u32)TEXTURE_STRAIGHT;
    if ((w & (w - 1)) != 0 || (h & (h - 1)) != 0) *lies &= ~(u32)TEXTURE_POWERS;
  }
  if (last < BIT64(32) - 4 * MIB) *reach = (u32)last;
}

/** The words of a state, if they're there: nothing's said. */
static bool words_of(struct card *c, const struct space *s, u64 state, u32 *to) {
  struct region_look l;
  bool writable, plain;
  space_look(c, s, state, &l);
  const u8 *const at = entry_look(c, l.pages != NULL ? l.pages[state / PAGE % 512] : l.large, state, l.pages == NULL, &writable, &plain);
  if (at == NULL) return false;
  memcpy(to, at + state % PAGE, 64);
  return true;
}
static bool stale(const struct context *x, const struct surface *s) {
  return s->type != TYPE_NULL && s->type != TYPE_BUFFER && s->type != TYPE_SCRATCH && s->format != NULL &&
         written_stale(x, s, s->type == TYPE_3D ? 0 : s->first_layer, s->first_level) != NULL;
}
static void forget(struct gpu_surfaces *a) {
  if (a->n == 0) return;
  memset(a->slots, 0, sizeof a->slots);
  memset(a->slots_there.map, 0, sizeof a->slots);
  a->n = 0;
}
void gpu_surfaces_ready(struct gpu_surfaces *a, struct worker *w, struct gpu_push *push) {
  const struct space *const s = &w->x->job.space;
  if (a->space.root != s->root || a->space.asid != s->asid) forget(a);
  a->space = *s;
  for (u32 i = 0; i < a->n; i++) {
    u32 now[16];
    if (a->one[i].state == GONE) continue;
    if (words_of(w->x->c, s, a->one[i].state, now) && memcmp(now, a->one[i].words, 64) == 0 && !stale(w->x, &a->one[i].s)) continue;
    // (Its slot stays taken: others were put behind it.)
    a->one[i].state = a->slots[a->one[i].slot].state = GONE;
    slot_out(a, a->one[i].slot);
  }
  push->slots = a->slots_there.at;
  push->slots_n = SLOTS - 1;
}
/** Which of `one` a state is, or ONES. */
static u32 number_of(const struct gpu_surfaces *a, u64 state) {
  u32 at = (u32)(state >> 6) * 0x9e3779b1u >> 12;
  for (u32 n = 0; n < GPU_PROBES; n++, at++) {
    if (a->slots[at % SLOTS].state == state) return (u32)((a->slots[at % SLOTS].surface - a->there.at) / sizeof(struct gpu_surface));
    if (a->slots[at % SLOTS].state == 0) break;
  }
  return ONES;
}
bool gpu_surface_want(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u64 state) {
  state &= 0xffffffffffc0ull;
  if (number_of(a, state) != ONES) return true;
  if (a->n == SURFACES) forget(a);
  u32 at = (u32)(state >> 6) * 0x9e3779b1u >> 12, n = 0;
  while (n < GPU_PROBES && a->slots[at % SLOTS].state > GONE) at++, n++;
  if (n == GPU_PROBES) {
    forget(a);
    at = (u32)(state >> 6) * 0x9e3779b1u >> 12;
  }
  const u32 i = a->n;
  if (!words_of(w->x->c, &a->space, state, a->one[i].words)) return false;
  // (What there's to say of it says the CPU, once a thread really asks for it.)
  struct surface *const there = &a->one[i].s;
  bool nothing = true;
  for (u32 k = 0; k < 16; k++) nothing &= a->one[i].words[k] == 0;
  say_quiet(true);
  const bool good = !nothing && surface_of(w->x->c, there, a->one[i].words, "") && say_unsaid() == 0;
  say_quiet(false);
  struct gpu_surface *const to = &a->one[i].made;
  if (!good || stale(w->x, there) || !made(there, to)) return false;
  a->one[i].state = state;
  a->one[i].slot = at % SLOTS;
  lay(there, &a->one[i].bound, &a->one[i].reach, &a->one[i].lies);
  a->n++;
  memcpy((struct gpu_surface *)a->there.map + i, to, sizeof *to);
  a->slots[at % SLOTS] = (struct gpu_slot){state, a->there.at + i * sizeof *to};
  slot_out(a, at % SLOTS);
  return true;
}
/** The state that a slot names; 0: it isn't there. */
static u64 state_of_slot(const struct gpu_surfaces *a, struct worker *w, const struct shader *s, u32 slot) {
  const u64 at = s->binding_table + slot * 4;
  u32 words[16];
  return words_of(w->x->c, &a->space, at & ~63ull, words) ? (s->surfaces + (words[at / 4 % 16] & ~63u)) & 0xffffffffffc0ull : 0;
}
bool gpu_surface_want_slot(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u32 slot) {
  const u64 state = state_of_slot(a, w, s, slot);
  return state != 0 && gpu_surface_want(a, w, s, state);
}

// ---------------------------------------------------------- made for a program

/** A sampler's words, as far as they say something of what a message gives: filters and the level's bias; the least and the largest, and how it's
 *  compared; how it goes on beyond the edges of u and v, how places are counted, probes. false: it's one that programs aren't made for. */
static bool sampler_words(struct gpu_surfaces *a, struct worker *w, const struct message_kind *k, u64 at, u32 how[4], bool *skips_srgb) {
  u32 all[16];
  if (at % 16 != 0 || !words_of(w->x->c, &a->space, at & ~63ull, all)) return false;
  const u32 *const p = &all[at / 4 % 16];
  const u32 wraps[2] = {(u32)get(p, SAM_TCXAddressControlMode), (u32)get(p, SAM_TCYAddressControlMode)};
  if (on(p, SAM_SamplerDisable) || (on(p, SAM_ReductionTypeEnable) && get(p, SAM_ReductionType) >= 2)) return false;
  // (The border's color is somewhere else.)
  for (int i = 0; i < 2; i++)
    if (wraps[i] == 4 || wraps[i] == 6) return false;
  *skips_srgb = on(p, SAM_SRGBDECODE);
  how[0] = p[0] & 0x3ffffe;
  how[1] = (p[1] & 0xffffff00) | (k->compares ? p[1] & 0xe : 0);
  how[3] = (p[3] & 0x5f8) | (get(p, SAM_MinModeFilter) == 2 ? p[3] & 0x380000 : 0);
  return true;
}
bool gpu_texture_of(struct gpu_surfaces *a, struct worker *w, const struct gpu_can *can, const struct shader *s, const struct gpu_message *m, struct gpu_texture *t) {
  const u32 d = m->descriptor, slot = d & 255;
  const struct message_kind *const k = &KINDS[SAMPLER_TYPE(d)];
  *t = (struct gpu_texture){.ip = m->ip};
  if (!m->fixed || m->in_a0 || m->bindless || slot >= 240 || k->name == NULL) return false;
  const u64 state = state_of_slot(a, w, s, slot);
  if (state == 0 || !gpu_surface_want(a, w, s, state)) return false;
  const u32 i = number_of(a, state);
  if (i == ONES) return false;
  const struct surface *const from = &a->one[i].s;
  t->type = (u32)from->type;
  if (from->type == TYPE_NULL) return gpu_code_samples(can, t, d, m->first, m->lanes, s->cr0);
  if ((from->type != TYPE_2D && from->type != TYPE_BUFFER) || a->one[i].reach == 0) return false;
  const bool samples = k->kind == SAMPLE || k->kind == GATHER, reads = samples || k->kind == FETCH;
  bool skips_srgb = false;
  if (samples && (from->type != TYPE_2D || from->samples > 1 || from->least_level > 0 || (d >> 19 & 1) || !sampler_words(a, w, k, s->samplers + FIELD(d, 11, 8) * 16, t->how, &skips_srgb)))
    return false;
  t->flags = from->floats ? TEXTURE_FLOATS : 0;
  if (k->kind == ASK_SIZE && from->array) t->flags |= TEXTURE_ARRAY;
  if (k->kind == ASK_MCS && from->aux == 2) t->flags |= TEXTURE_PLANES;
  if (k->kind == ASK_MCS || k->kind == ASK_SAMPLES || k->kind == FETCH) t->samples = from->samples;
  if (reads) {
    const struct format *const f = from->format;
    const struct gpu_surface *const all = &a->one[i].made;
    if (f == NULL || f->codec != PLAIN || !surface_in_step(from) || (from->interleaved && from->samples > 1)) return false;
    if (f->srgb && !skips_srgb) t->flags |= TEXTURE_SRGB;
    t->flags |= (u32)f->spread << 12 | (a->one[i].lies & TEXTURE_STRAIGHT);
    t->bytes = from->bytes;
    t->select = all->select;
    t->bits = all->bits;
    memcpy(t->channel, all->channel, sizeof t->channel);
    memcpy(t->u, all->u, sizeof t->u);
    memcpy(t->v, all->v, sizeof t->v);
    memcpy(t->w, all->w, sizeof t->w);
    bool lod = samples;
    for (u32 n = 0; n < COUNT(k->parameters) && k->parameters[n] != END; n++) lod |= k->parameters[n] == LOD;
    if (from->levels > 1 && lod) t->flags |= TEXTURE_LEVELS;
    const bool turns = FIELD(t->how[3], 8, 6) <= 1 || FIELD(t->how[3], 5, 3) <= 1;
    if (samples && turns) t->flags |= a->one[i].lies & TEXTURE_POWERS;
    if (samples && from->array && from->layers > 1) t->flags |= TEXTURE_ARRAY;
    // (Levels are counted from its first one on; what a program does goes by the size of the whole.)
    if (samples && from->first_level != 0) return false;
  }
  return gpu_code_samples(can, t, d, m->first, m->lanes, s->cr0);
}
void gpu_surfaces_bind(struct gpu_surfaces *a, struct worker *w, const struct gpu_can *can, const struct gpu_table *table, const struct shader *s, const struct gpu_texture *t,
                       const struct gpu_message *const *m, u32 n, u64 pixels, struct gpu_push *push) {
  push->bound = a->bound.at;
  u32 lists = 0;
  u64 list[LISTS < 2048 ? LISTS : 2048];
  for (u32 place = 0; place < GPU_BOUND; place++) {
    struct gpu_bound now = {0};
    bool any = false, good = true;
    u32 i = ONES;
    for (u32 k = 0; k < n; k++) {
      struct gpu_texture is;
      if (t[k].place != place) continue;
      good &= gpu_texture_of(a, w, can, s, m[k], &is);
      is.place = place;
      good = good && memcmp(&is, &t[k], sizeof is) == 0;
      if (good) i = number_of(a, state_of_slot(a, w, s, m[k]->descriptor & 255));
      any = true;
    }
    if (!any) continue;
    if (good && i != ONES) {
      const u32 regions = (u32)(((u64)a->one[i].reach + 2 * MIB - 1) >> 21);
      now = a->one[i].bound;
      if (regions <= COUNT(list) && lists + regions <= LISTS) {
        // In one piece, if there's a copy of it.
        const u64 from = (now.begins + now.level[0].from) & ~(u64)(PAGE - 1), end = now.begins + a->one[i].reach;
        const u64 copy = now.levels == 0 ? 0 : gpu_image_of(a->images, &a->space, from, end - from, gpu_table_epoch_is(table), pixels);
        if (copy == 0) gpu_table_list(table, now.begins, regions, list);
        else
          for (u32 k = 0; k < regions; k++) list[k] = (copy - (from - now.begins) + k * 2 * MIB) | GPU_THERE;
        now.regions = a->bound.at + (GPU_BOUND * sizeof now + lists * 8ull);
        memcpy((u8 *)a->bound.map + GPU_BOUND * sizeof now + lists * 8ull, list, regions * 8ull);
        lists += regions;
      } else now.levels = 0;
    }
    memcpy((struct gpu_bound *)a->bound.map + place, &now, sizeof now);
  }
  // (If it can't be now, the pool goes on with nothing, and what came of threads isn't looked at.)
  gpu_images_go(a->images, w);
}
