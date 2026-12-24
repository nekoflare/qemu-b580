// The guest's surfaces for shaders on the host's GPU. Their states are taken
// apart here, by surface.c, as for the CPU's sampler, and where levels lie is
// worked out; the GPU finds them by the address of the state. One that nobody
// asked for yet isn't there: the thread stops, and it is for the next.
//
// What the CPU would say a word about stays the CPU's: a state that's wrong, a
// texture that was drawn to and not flushed. So do formats that library.comp
// doesn't have.
#include "gpu_surface.h"
#include <stdlib.h>

enum { SURFACES = 1024, SLOTS = 4096, TILINGS_MOST = 32, GONE = 1 };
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
  } one[SURFACES];
  u32 n;
  struct gpu_slot slots[SLOTS];
  struct gpu_buffer there, slots_there, tables;
  const struct tiling *tilings[TILINGS_MOST];
  u32 tilings_n;
};
/** A tiling's tables, as they are in struct tiling. */
struct tables {
  u16 across[1024], down[256], deep[32];
};

struct gpu_surfaces *gpu_surfaces_new(struct gpu_device *d) {
  struct gpu_surfaces *const a = calloc(1, sizeof *a);
  if (a == NULL) return NULL;
  a->d = d;
  if (gpu_buffer_new(d, &a->there, SURFACES * sizeof(struct gpu_surface), GPU_NEAR) && gpu_buffer_new(d, &a->slots_there, sizeof a->slots, GPU_NEAR) &&
      gpu_buffer_new(d, &a->tables, TILINGS_MOST * sizeof(struct tables), GPU_NEAR)) {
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
  gpu_buffer_free(a->d, &a->tables);
  free(a);
}
static void slot_out(struct gpu_surfaces *a, u32 slot) { memcpy((struct gpu_slot *)a->slots_there.map + slot, &a->slots[slot], sizeof a->slots[0]); }

static u64 tables_of(struct gpu_surfaces *a, const struct tiling *t) {
  u32 n = 0;
  while (n < a->tilings_n && a->tilings[n] != t) n++;
  if (n == TILINGS_MOST) return 0;
  if (n == a->tilings_n) {
    a->tilings[a->tilings_n++] = t;
    struct tables one;
    memcpy(one.across, t->across, sizeof one.across);
    memcpy(one.down, t->down, sizeof one.down);
    memcpy(one.deep, t->deep, sizeof one.deep);
    memcpy((struct tables *)a->tables.map + n, &one, sizeof one);
  }
  return a->tables.at + n * sizeof(struct tables);
}
/** false: the CPU's to read. */
static bool made(struct gpu_surfaces *a, const struct surface *s, struct gpu_surface *to) {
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
    to->tiling = tables_of(a, s->tiling);
    if (to->tiling == 0) return false;
    to->bits = s->tiling->u | (u32)s->tiling->v << 5 | (u32)s->tiling->r << 10 | (u32)s->tiling->s << 15;
  }
  for (u32 l = 0; l < LEVELS; l++) {
    if (s->at[l].x > 0xffff || s->at[l].y > 0xffff) return false;
    to->at[l] = s->at[l].x | s->at[l].y << 16;
    to->z[l] = s->at[l].z;
  }
  return true;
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
bool gpu_surface_want(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u64 state) {
  state &= 0xffffffffffc0ull;
  for (u32 i = 0; i < a->n; i++)
    if (a->one[i].state == state) return true;
  if (a->n == SURFACES) forget(a);
  u32 at = (u32)(state >> 6) * 0x9e3779b1u >> 12, n = 0;
  while (n < GPU_PROBES && a->slots[at % SLOTS].state > GONE) at++, n++;
  if (n == GPU_PROBES) {
    forget(a);
    at = (u32)(state >> 6) * 0x9e3779b1u >> 12;
  }
  const u32 i = a->n;
  if (!words_of(w->x->c, &a->space, state, a->one[i].words)) return false;
  const struct surface *const there = surface_in(w, s, state, "sampler message");
  struct gpu_surface to;
  if (there == NULL || stale(w->x, there) || !made(a, there, &to)) return false;
  a->one[i].state = state;
  a->one[i].slot = at % SLOTS;
  a->one[i].s = *there;
  a->n++;
  memcpy((struct gpu_surface *)a->there.map + i, &to, sizeof to);
  a->slots[at % SLOTS] = (struct gpu_slot){state, a->there.at + i * sizeof to};
  slot_out(a, at % SLOTS);
  return true;
}
bool gpu_surface_want_slot(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u32 slot) {
  const u64 at = s->binding_table + slot * 4;
  u32 words[16];
  return words_of(w->x->c, &a->space, at & ~63ull, words) && gpu_surface_want(a, w, s, s->surfaces + (words[at / 4 % 16] & ~63u));
}
