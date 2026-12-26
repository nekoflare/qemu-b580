// The render engine, and the compute one: what client 3's commands say is kept
// (struct state), and what they ask for (a draw, a dispatch, a clear) is
// carried out with that by the files beside this one (render.h).
#include "render.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

enum { MAGIC = 0xb580c003 };
struct render {
  struct context contexts[ENGINES];
  struct pool *pool;
  /** Whose work the pool has. */
  struct context *working;
  struct request request;
};
static u16 by_opcode[0x2000];
/** Where each command's words are in struct state's `words`, by its place in PACKETS; -1: they aren't kept so. */
static int word_places[160];

/** A command's place in PACKETS; -1: there's none of that name. */
static int place_of(u32 op) {
  if (op < 0x6000 || op >= 0x8000) return -1;
  return (int)by_opcode[op - 0x6000] - 1;
}

const u32 *packet(const struct state *s, u32 op) {
  const int p = place_of(op);
  if (p < 0 || word_places[p] < 0) bug("the state of command %04x is asked for, and it has none", op);
  return &s->words[word_places[p]];
}
bool was_sent(const struct state *s, u32 op) {
  const int p = place_of(op);
  return p >= 0 && (s->sent[p / 32] >> p % 32 & 1);
}
const char *packet_name(u32 op) {
  const int p = place_of(op);
  return p < 0 ? NULL : PACKETS[p].name;
}
static u32 *words_of(struct state *s, u32 op) { return (u32 *)packet(s, op); }

const u32 RENDER_STATE_BYTES = sizeof(struct state);
_Static_assert(sizeof(struct state) <= 7040, "a context's image has that much room for it (parts.h)");

void render_new(struct card *c) {
  struct render *r = c->render = calloc(1, sizeof *r);
  if (PACKETS_COUNT > COUNT(word_places)) bug("too many commands");
  u32 at = 0;
  for (u32 i = 0; i < PACKETS_COUNT; i++) {
    by_opcode[PACKETS[i].opcode - 0x6000] = (u16)(i + 1);
    const u32 op = PACKETS[i].opcode;
    const bool kept = PACKETS[i].words > 0 && op < 0x7a00 && op != OP_VFI && !(op >= 0x7208 && op < 0x7300);
    word_places[i] = kept ? (int)at : -1;
    if (kept) at += PACKETS[i].words;
  }
  if (at > COUNT(((struct state *)0)->words)) bug("commands have %u words", at);
  surfaces_new();
  r->pool = pool_new(c);
  for (int e = 0; e < ENGINES; e++) r->contexts[e] = (struct context){.c = c, .engine = (enum engine)e, .pool = r->pool};
}
void render_reset(struct card *c) {
  struct render *r = c->render;
  pool_stop(r->pool);
  for (int e = 0; e < ENGINES; e++) {
    memset(&r->contexts[e].state, 0, sizeof r->contexts[e].state);
    r->contexts[e].written_n = 0;
  }
}
u64 render_faulted(const struct card *c) { return pool_faulted(c->render->pool); }
void render_stop(struct card *c, enum engine e) {
  struct render *r = c->render;
  if (r->working == &r->contexts[e]) pool_stop(r->pool);
}
void render_fresh(struct card *c, enum engine e) {
  struct context *x = &c->render->contexts[e];
  render_stop(c, e);
  memset(x->state.sent, 0, sizeof x->state.sent);
  x->written_n = 0;
  x->walked = false;
}
void render_save(struct card *c, enum engine e, void *to) { memcpy(to, &c->render->contexts[e].state, sizeof(struct state)); }
void render_load(struct card *c, enum engine e, const void *from) {
  struct context *x = &c->render->contexts[e];
  // (Another context comes: what was being drawn isn't any more.)
  render_stop(c, e);
  memcpy(&x->state, from, sizeof x->state);
  if (x->state.magic != MAGIC) memset(&x->state, 0, sizeof x->state);
  x->state.magic = MAGIC;
  if (x->state.elements_n > VERTEX_ELEMENTS) x->state.elements_n = 0;
  x->written_n = 0;
}

// ---------------------------------------------------------------- the state

/** A word whose upper half says which bits of its lower half are meant. */
static u32 masked(u32 was, u32 now) { return ((was & ~(now >> 16)) | (now & now >> 16)) & 0xffff; }

/** One that has several kinds of base addresses, each with a bit that says it's meant. */
static void base_addresses(struct context *x, const u32 *w) {
  u32 *to = words_of(&x->state, OP_SBA);
  static const u8 pairs[] = {1, 4, 6, 8, 10, 16, 19};
  for (u32 i = 0; i < COUNT(pairs); i++)
    if (w[pairs[i]] & 1) memcpy(&to[pairs[i]], &w[pairs[i]], 8);
  for (u32 i = 12; i < 16; i++)
    if (w[i] & 1) to[i] = w[i];
  if (w[16] & 1) to[18] = w[18];
  if (w[19] & 1) to[21] = w[21];
  to[3] = w[3];
}
static void depth_stencil(struct state *s, const u32 *w) {
  u32 *to = words_of(s, OP_DST);
  // (Parts of it can be left as they were.)
  const bool state = on(w, DST_StencilStateModifyDisable), depth = on(w, DST_DepthStateModifyDisable);
  const u32 depth_bits = 0xe3, stencil_bits = ~depth_bits;
  to[1] = (to[1] & ((state ? stencil_bits : 0) | (depth ? depth_bits : 0))) | (w[1] & ((state ? 0 : stencil_bits) | (depth ? 0 : depth_bits)));
  const bool test = on(w, DST_StencilTestMaskModifyDisable), write = on(w, DST_StencilWriteMaskModifyDisable);
  const u32 kept = (test ? 0xff00ff00 : 0) | (write ? 0x00ff00ff : 0);
  to[2] = (to[2] & kept) | (w[2] & ~kept);
  if (!on(w, DST_StencilReferenceValueModifyDisable)) to[3] = w[3];
}
static void constants(struct state *s, const u32 *w, u32 n) {
  // For each stage that's named: which of the four buffers are told of, and those, two words each.
  const u32 stages = (u32)get(w, CALL_ShaderUpdateEnable), mask = (u32)get(w, CALL_PointerBufferMask);
  static const u8 order[STAGES] = {VERTEX, HULL, DOMAIN_, GEOMETRY, PIXEL};
  for (u32 i = 0; i < STAGES; i++) {
    if (!(stages >> i & 1)) continue;
    u32 at = 2;
    for (u32 b = 0; b < 4; b++) {
      const bool there = (mask >> b & 1) && at + 2 <= n;
      s->push[order[i]].units[b] = there ? (u32)get(&w[at], CAD_ConstantBufferReadLength) : 0;
      s->push[order[i]].at[b] = there ? get(&w[at], CAD_PointerToConstantBuffer) : 0;
      if (there) at += 2;
    }
  }
}
static void constants_of(struct state *s, u32 stage, const u32 *w) {
  static const u32 lengths[] = {CB_ReadLength_0, CB_ReadLength_1, CB_ReadLength_2, CB_ReadLength_3};
  static const u32 buffers[] = {CB_Buffer_0, CB_Buffer_1, CB_Buffer_2, CB_Buffer_3};
  for (u32 b = 0; b < 4; b++) {
    s->push[stage].units[b] = (u32)get(&w[1], lengths[b]);
    s->push[stage].at[b] = get(&w[1], buffers[b]);
  }
}

/** Keeps what it says; false: it's no command for the state. */
static bool keep(struct context *x, const u32 *w, u32 n) {
  struct state *s = &x->state;
  const u32 op = w[0] >> 16;
  const int p = place_of(op);
  if (p < 0) return false;
  switch (op) {
  case OP_SBA:
    // (Before the first draw there's nothing yet that could be lost.)
    for (u32 i = 0; i < x->written_n; i++)
      if (x->written[i].unflushed && (w[4] & 1) && memcmp(&w[4], words_of(s, op) + 4, 8) != 0) {
        say(x->c, WRONG, "%s: STATE_BASE_ADDRESS moves surfaces' states while what was drawn is still in the render cache: PIPE_CONTROL with a stall and "
                         "Render Target Cache Flush has to come first (workarounds 14016407139 and 18039438632)",
            x->job.who);
        break;
      }
    base_addresses(x, w);
    break;
  case OP_DST: depth_stencil(s, w); break;
  case OP_DBT: {
    u32 *to = words_of(s, op);
    if (!on(w, DBT_DepthBoundsTestEnableModifyDisable)) to[1] = w[1];
    if (!on(w, DBT_DepthBoundsTestValueModifyDisable)) memcpy(&to[2], &w[2], 8);
    break;
  }
  case OP_MODE:
  case OP_SCM: {
    u32 *to = words_of(s, op);
    for (u32 i = 1; i < PACKETS[p].words && i < n; i++) to[i] = masked(to[i], w[i]);
    break;
  }
  case OP_VBS:
    for (u32 i = 1; i + 4 <= n; i += 4) {
      const u32 b = (u32)get(&w[i], VB_VertexBufferIndex);
      if (b >= VERTEX_BUFFERS) say(x->c, WRONG, "%s: 3DSTATE_VERTEX_BUFFERS has a buffer %u, and there are 33", x->job.who, b);
      else if (on(&w[i], VB_AddressModifyEnable)) memcpy(s->buffers[b], &w[i], 16);
      else s->buffers[b][0] = w[i];
    }
    if ((n - 1) % 4 != 0) say(x->c, WRONG, "%s: 3DSTATE_VERTEX_BUFFERS has %u words, and each buffer has 4", x->job.who, n);
    break;
  case OP_VES:
    s->elements_n = least((n - 1) / 2, VERTEX_ELEMENTS);
    if (n - 1 > VERTEX_ELEMENTS * 2) say(x->c, WRONG, "%s: 3DSTATE_VERTEX_ELEMENTS has %u elements, and 34 are the most", x->job.who, (n - 1) / 2);
    memcpy(s->elements, &w[1], s->elements_n * 8);
    break;
  case OP_VFI: {
    const u32 e = n > 1 ? (u32)get(w, VFI_VertexElementIndex) : VERTEX_ELEMENTS;
    if (e < VERTEX_ELEMENTS && n > 2) memcpy(s->instancing[e], &w[1], 8);
    else say(x->c, WRONG, "%s: 3DSTATE_VF_INSTANCING is for element %u, and there are 34", x->job.who, e);
    break;
  }
  case OP_CALL: constants(s, w, n); break;
  case OP_CON: constants_of(s, VERTEX, w); break;
  case OP_CON + 1: constants_of(s, GEOMETRY, w); break;
  case OP_CON + 2: constants_of(s, PIXEL, w); break;
  case OP_CON + 4: constants_of(s, HULL, w); break;
  case OP_CON + 5: constants_of(s, DOMAIN_, w); break;
  case OP_SOD: memcpy(s->decls, &w[1], least(n - 1, COUNT(s->decls)) * 4); break;
  default:
    if (word_places[p] < 0) return false;
    memcpy(&s->words[word_places[p]], w, least(n, PACKETS[p].words) * 4);
  }
  s->sent[p / 32] |= 1u << p % 32;
  return true;
}

/** The other way round from get(). */
static void put(u32 *w, u32 field, u64 v) {
  const u32 at = field & 0x1fff, bits = (field >> 13 & 63) + 1;
  if ((field >> 19 & 7) == 3) v >>= at % 32;
  for (u32 i = 0; i < bits; i++)
    if (v >> i & 1) w[(at + i) / 32] |= 1u << (at + i) % 32;
    else w[(at + i) / 32] &= ~(1u << (at + i) % 32);
}
/**
 * What has to be there before what: 0 where states are, and what's set aside for stages (push constants, the URB, binding tables); 1 all else;
 * 2 constants, for which a real card waits until there's room, for ever if there's none. -1: it's none of those, or says what another has.
 */
static int turn_of(const struct state *s, u32 op) {
  if (op == OP_PSEL || op == OP_CFE) return -1;
  if (op == OP_CALL) return 2;
  if (op >= OP_CON && op <= OP_CON + 5 && op != OP_CON + 3) return was_sent(s, OP_CALL) ? -1 : 2;
  return op == OP_SBA || (op >= 0x7912 && op <= 0x7916) || (op >= 0x7858 && op <= 0x785b) || op == 0x787f || op == 0x7880 || op == 0x7919 ? 0 : 1;
}
/** PIPE_CONTROL, with a stall and everything flushed, and the pipeline there is from then on: 0 is 3D's, 2 is for compute shaders. */
static u32 pipeline(u32 *to, u32 select, u32 which) {
  static const u32 flush[6] = {0x7a000004, 1 << 20 | 1 << 12 | 1 << 5 | 1};
  memcpy(to, flush, sizeof flush);
  to[6] = (select & ~3u) | OP_PSEL << 16 | 0x300 | which;
  return 7;
}
u32 render_state_commands(struct card *c, enum engine e, u32 *to, u32 room) {
  const struct state *s = &c->render->contexts[e].state;
  // (Compute engines have the one pipeline. CFE_STATE is for that, and all that's 3DSTATE for the other.)
  // (And where a driver never chose one, as Mesa doesn't on this architecture, neither is it here.)
  const bool both = ENGINE[e].irq_class != 5 && was_sent(s, OP_PSEL), computes = both && was_sent(s, OP_CFE);
  const u32 select = was_sent(s, OP_PSEL) ? packet(s, OP_PSEL)[0] : 0;
  u32 n = both ? pipeline(to, select, 0) : 0;
  for (u32 k = 0; k < 3 * PACKETS_COUNT; k++) {
    const u32 op = PACKETS[k % PACKETS_COUNT].opcode;
    const int p = place_of(op);
    if (!was_sent(s, op) || turn_of(s, op) != (int)(k / PACKETS_COUNT)) continue;
    if (n + 300 > room) bug("a context's state is %u words of commands", n);
    u32 *const w = to + n;
    u32 many = PACKETS[p].words;
    if (word_places[p] >= 0) memcpy(w, packet(s, op), many * 4);
    switch (op) {
    case OP_DST: w[0] = 0; break;
    case OP_DBT: w[0] = 0; break;
    case OP_WMHZ: w[0] = w[1] = 0; break; // (It would clear once more.)
    case OP_MODE:
    case OP_SCM:
      for (u32 i = 1; i < many; i++) w[i] |= 0xffff0000;
      break;
    case OP_VBS:
      many = 1;
      for (u32 b = 0; b < VERTEX_BUFFERS; b++) {
        if ((s->buffers[b][0] | s->buffers[b][1] | s->buffers[b][2] | s->buffers[b][3]) == 0) continue;
        memcpy(&w[many], s->buffers[b], 16);
        put(&w[many], VB_AddressModifyEnable, 1);
        many += 4;
      }
      w[0] = 0;
      if (many == 1) continue;
      break;
    case OP_VES:
      w[0] = 0;
      memcpy(&w[1], s->elements, s->elements_n * 8);
      many = 1 + 2 * s->elements_n;
      if (many == 1) continue;
      break;
    case OP_VFI:
      for (u32 i = 0; i < VERTEX_ELEMENTS; i++) {
        w[3 * i] = OP_VFI << 16 | 1;
        memcpy(&w[3 * i + 1], s->instancing[i], 8);
        put(&w[3 * i], VFI_VertexElementIndex, i);
      }
      n += 3 * VERTEX_ELEMENTS;
      continue;
    case OP_CALL: {
      static const u8 order[STAGES] = {VERTEX, HULL, DOMAIN_, GEOMETRY, PIXEL};
      for (u32 i = 0; i < STAGES; i++) {
        u32 *const v = w + 10 * i;
        memset(v, 0, 40);
        v[0] = OP_CALL << 16 | 8;
        put(v, CALL_ShaderUpdateEnable, 1u << i);
        put(v, CALL_PointerBufferMask, 15);
        for (u32 b = 0; b < 4; b++) {
          put(&v[2 + 2 * b], CAD_ConstantBufferReadLength, s->push[order[i]].units[b]);
          put(&v[2 + 2 * b], CAD_PointerToConstantBuffer, s->push[order[i]].at[b]);
        }
      }
      n += 10 * STAGES;
      continue;
    }
    case OP_CON:
    case OP_CON + 1:
    case OP_CON + 2:
    case OP_CON + 4:
    case OP_CON + 5: {
      static const u8 stages[] = {VERTEX, GEOMETRY, PIXEL, 0, HULL, DOMAIN_};
      static const u32 lengths[] = {CB_ReadLength_0, CB_ReadLength_1, CB_ReadLength_2, CB_ReadLength_3};
      static const u32 buffers[] = {CB_Buffer_0, CB_Buffer_1, CB_Buffer_2, CB_Buffer_3};
      memset(w, 0, many * 4);
      for (u32 b = 0; b < 4; b++) {
        put(&w[1], lengths[b], s->push[stages[op - OP_CON]].units[b]);
        put(&w[1], buffers[b], s->push[stages[op - OP_CON]].at[b]);
      }
      break;
    }
    case OP_SOD:
      w[0] = 0;
      many = 1 + COUNT(s->decls);
      memcpy(&w[1], s->decls, sizeof s->decls);
      break;
    default:
      if (word_places[p] < 0) continue;
    }
    if (many > 1) w[0] = (w[0] & 0xff00) | op << 16 | (many - 2);
    n += many;
  }
  if (n + 20 > room) bug("a context's state is %u words of commands", n);
  if (was_sent(s, OP_CFE)) {
    if (both) n += pipeline(to + n, select, 2);
    memcpy(to + n, packet(s, OP_CFE), 24);
    n += 6;
  }
  if (both && (computes || (select & 3) != 0)) n += pipeline(to + n, select, select & 3);
  return n;
}
u64 render_draws(struct card *c, enum engine e) { return c->render->contexts[e].draws; }

// ---------------------------------------------------------------- caches

/** For what's drawn to and read by several workers at once. */
static pthread_mutex_t caches = PTHREAD_MUTEX_INITIALIZER;

/** A level's memory, from its first texel's tile to its last one's: what's near to it, too, but no other surface is in between. */
static bool stretch(const struct surface *s, u32 z, u32 level, u64 *from, u64 *to) {
  const u32 w = minified(s->width, level), h = minified(s->height, level);
  *from = surface_at(s, 0, 0, z, level, 0, 0);
  *to = surface_at(s, w - 1, h - 1, z, level, s->samples - 1, 0) + s->bytes;
  if (s->tile != LINEAR) {
    const u64 tile = s->tile == TILE64 ? 65536 : 4096;
    *from &= ~(tile - 1);
    *to = (*to + tile - 1) & ~(tile - 1);
  }
  return *to >= *from;
}
void surface_resolved(struct worker *w, const struct surface *s, u32 z, u32 level) {
  u64 from, to;
  if (!stretch(s, z, level, &from, &to)) return;
  const u8 *const all = vram(w->x->c, 0, 1, "the renderer");
  for (u64 at = from & ~(u64)(PAGE - 1); at < to; at += PAGE) {
    const u8 *p = reach_at(&w->reach, at, true);
    if (p == NULL) return;
    if (p >= all && (u64)(p - all) < VRAM) vram_compressed(w->x->c, (u64)(p - all), PAGE, false);
  }
}
void written_to(struct context *x, const struct surface *s, u32 z, u32 level, bool by_port) {
  u64 from, to;
  if (!stretch(s, z, level, &from, &to)) return;
  pthread_mutex_lock(&caches);
  for (u32 i = 0; i < x->written_n; i++)
    if (x->written[i].from == from && x->written[i].to == to) {
      if (!x->written[i].unflushed) x->written[i].draw = x->draws;
      x->written[i].unflushed = true;
      x->written[i].by_port = by_port;
      pthread_mutex_unlock(&caches);
      return;
    }
  if (x->written_n == WRITTEN) {
    // (The oldest is forgotten.)
    memmove(&x->written[0], &x->written[1], (WRITTEN - 1) * sizeof x->written[0]);
    x->written_n--;
  }
  x->written[x->written_n++] = (struct written){from, to, true, by_port, x->draws};
  pthread_mutex_unlock(&caches);
}
const char *written_stale(const struct context *x, const struct surface *s, u32 z, u32 level) {
  const u64 at = surface_at(s, 0, 0, z, level, 0, 0);
  const struct written *found = NULL;
  pthread_mutex_lock(&caches);
  for (u32 i = 0; i < x->written_n && found == NULL; i++)
    if (at >= x->written[i].from && at < x->written[i].to && x->written[i].draw != x->draws) found = &x->written[i];
  const bool unflushed = found != NULL && found->unflushed, by_port = found != NULL && found->by_port;
  pthread_mutex_unlock(&caches);
  if (found == NULL) return NULL;
  if (unflushed && by_port)
    return "is still in the data port's cache (PIPE_CONTROL's HDC Pipeline Flush, with a command streamer stall, has to come first)";
  return unflushed ? "is still in the render cache (PIPE_CONTROL's Render Target Cache Flush, with a command streamer stall and a write "
                          "after it, has to come first)"
                        : "was written back, but the sampler still has what was there before (PIPE_CONTROL's Texture Cache Invalidation has to "
                          "come first)";
}
/** Caches are written back (what's in memory only once the pipeline has come to its end, too), or forget. */
static void caches_do(struct context *x, bool written_back, bool ports, bool texture_forgets) {
  u32 n = 0;
  for (u32 i = 0; i < x->written_n; i++) {
    struct written *t = &x->written[i];
    if (t->by_port ? ports : written_back) t->unflushed = false;
    if (texture_forgets && !t->unflushed) continue;
    x->written[n++] = *t;
  }
  x->written_n = n;
}
void render_flush(struct card *c, const struct job *j, u32 flags0, u32 flags1) {
  struct context *x = &c->render->contexts[j->engine];
  const u32 w[2] = {flags0, flags1};
  x->job = *j;
  gpu_look(c);
  if (on(w, PC_InstructionCacheInvalidateEnable)) eu_invalidate(c);
  if (on(w, PC_StateCacheInvalidationEnable)) x->walked = false;
  const bool flushed = on(w, PC_RenderTargetCacheFlushEnable) || on(w, PC_DepthCacheFlushEnable);
  const bool stalls = on(w, PC_CommandStreamerStallEnable) || on(w, PC_DepthStallEnable) || get(w, PC_PostSyncOperation) != 0;
  // (Bit 5 of the second word is the DC flush. Which of the three a write of an image needs isn't known for sure: any of them will do here.)
  const bool ports = on(w, PC_HDCPipelineFlushEnable) || on(w, PC_UntypedDataPortCacheFlushEnable) || (flags1 & BIT(5));
  caches_do(x, flushed && stalls, ports && stalls, on(w, PC_TextureCacheInvalidationEnable));
}
/** RESOURCE_BARRIER, Xe2's own: one stage waits for others, whose caches are written back or forget (anv: emit_resource_barrier()). */
static void barrier(struct context *x, const u32 *w) {
  gpu_look(x->c);
  const u32 stages = w[1], whose = w[2];
  const u32 kind = stages >> 30;
  if (kind == 1 || kind == 2)
    say(x->c, UNKNOWN, "%s: RESOURCE_BARRIER in two halves (type %u): each is taken as all of it", x->job.who, kind);
  if (FIELD(stages, 23, 12) == 0) say(x->c, WRONG, "%s: RESOURCE_BARRIER names no stage that's waited for (Signal Stage)", x->job.who);
  if ((whose & BIT(27)) && !(FIELD(stages, 23, 12) & 16))
    say(x->c, NOTE, "%s: RESOURCE_BARRIER has the vertex fetcher's cache forget without waiting for the geometry stage: workaround 18037648410 wants that",
        x->job.who);
  // (Which bit is the data port's isn't known here.)
  caches_do(x, whose & (BIT(22) | BIT(23)), true, whose & BIT(25));
}

// ---------------------------------------------------------------- commands

void render_told(struct card *c, enum engine e, const u32 *words, u32 n) {
  static u32 whole[600];
  struct context *const x = &c->render->contexts[e];
  const u32 op = words[0] >> 16;
  const bool nothing = op == 0xac00 || op == 0x610b || (op & 0xfffc) == (OP_CW & 0xfffc) || (op & 0xff00) == 0x7b00 || (op & 0xff00) == 0x7c00;
  if (nothing) return;
  const int p = place_of(op);
  if (p < 0) return say(c, UNKNOWN, "%s: command %08x of client 3 isn't known, and a context may miss it that's made of this one", ENGINE[e].name, words[0]);
  if (x->state.magic != MAGIC) x->state.magic = MAGIC;
  if (PACKETS[p].words > n) {
    memset(whole, 0, sizeof whole);
    memcpy(whole, words, n * 4);
    words = whole;
  }
  keep(x, words, n);
}
enum result render_command(struct card *c, const struct job *j, const u32 *words, u32 n) {
  struct render *r = c->render;
  struct context *x = &r->contexts[j->engine];
  if (pool_busy(r->pool)) {
    // (While another engine's is worked on, this one's has to wait.)
    return r->working == x ? pool_more(r->pool) : MORE;
  }
  r->working = x;
  if (n == 0) return DONE;
  x->job = *j;
  if (x->state.magic != MAGIC) x->state.magic = MAGIC;
  // The words it should have: a command that's short is read on into the next one by the card.
  const u32 op = words[0] >> 16;
  const bool walker = (op & 0xfffc) == (OP_CW & 0xfffc), draws = (op & 0xff00) == 0x7b00 || (op & 0xff00) == 0x7c00;
  if (op == 0xac00) {
    if (n >= 5) barrier(x, words);
    return DONE;
  }
  // STATE_CONTEXT_DATA_BASE_ADDRESS (from Intel's driver for Windows): nothing here goes by it.
  if (op == 0x610b) return DONE;
  const int p = place_of(walker ? OP_CW : op);
  if (p < 0) {
    say(c, UNKNOWN, "%s: command %08x of client 3 isn't known: the card may hang by it", j->who, words[0]);
    return DONE;
  }
  static u32 whole[600];
  const u32 *w = words;
  if (PACKETS[p].words > n) {
    say(c, WRONG, "%s: %s has %u words, and should have %u: its length field (bits 7:0) is that less 2", j->who, PACKETS[p].name, n,
        PACKETS[p].words);
    memset(whole, 0, sizeof whole);
    memcpy(whole, words, n * 4);
    w = whole;
  }
  if (!walker && !draws) {
    if (op == OP_WMHZ && (on(w, WMHZ_DepthBufferClearEnable) || on(w, WMHZ_StencilBufferClearEnable) || on(w, WMHZ_DepthBufferResolveEnable) ||
                          on(w, WMHZ_DepthBufferPartialResolveEnable) || on(w, WMHZ_StencilBufferResolveEnable))) {
      keep(x, w, n);
      return pool_start(r->pool, x, clear_run, NULL);
    }
    if (op == OP_PSEL && (w[0] & 3) == 1 && FIELD(w[0], 9, 8) != 0)
      say(c, WRONG, "%s: PIPELINE_SELECT chooses the media pipeline, which this engine doesn't have", j->who);
    if (!keep(x, w, n)) say(c, UNKNOWN, "%s: %s isn't carried out here", j->who, PACKETS[p].name);
    return DONE;
  }
  x->draws++;
  r->request.n = least(n, COUNT(r->request.words));
  memcpy(r->request.words, w, r->request.n * 4);
  if (walker || op == OP_EID) dispatch_check(x, PACKETS[p].name);
  if (walker || op == OP_EID) return pool_start(r->pool, x, compute_run, &r->request);
  if (j->engine != RCS0) {
    say(c, WRONG, "%s: %s, which only the render engine carries out", j->who, PACKETS[p].name);
    return DONE;
  }
  if (op != OP_PRIM && op != OP_EDR) {
    say(c, UNKNOWN, "%s: %s: mesh shaders aren't there yet, and nothing is drawn", j->who, PACKETS[p].name);
    return DONE;
  }
  if (!state_check(x, PACKETS[p].name, op == OP_PRIM ? on(w, PRIM_VertexAccessType) : get(w, EDR_ArgumentFormat) == 1)) return DONE;
  return pool_start(r->pool, x, draw_run, &r->request);
}
