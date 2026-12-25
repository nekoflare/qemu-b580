// Draws: what a 3DPRIMITIVE or an indirect draw asks for, vertices fetched and
// shaded, and primitives made of them. It's done in batches of some hundred
// primitives, whose vertices are shaded once each.
#include "render_draw.h"
#include <stdlib.h>

enum {
  POINTS = 1,
  LINES,
  LINE_STRIP,
  TRIANGLES,
  TRIANGLE_STRIP,
  FAN,
  QUADS,
  QUAD_STRIP,
  LINES_ADJACENT,
  LINE_STRIP_ADJACENT,
  TRIANGLES_ADJACENT,
  TRIANGLE_STRIP_ADJACENT,
  STRIP_REVERSED,
  POLYGON,
  RECTANGLES,
  LINE_LOOP,
  POINTS_BACK,
  PATCHES = 32,
};
/** Registers with what an indirect draw is told: MMIO, from the render engine's 0x2000 on (iris: iris_emit_indirect_draw...). */
enum { R_START = 0x2430, R_COUNT = 0x2434, R_INSTANCES = 0x2438, R_FIRST_INSTANCE = 0x243c, R_BASE = 0x2440, R_XP0 = 0x2690 };

// ---------------------------------------------------------------- the state of vertices

static bool vertex_state(struct worker *w, struct draw *d) {
  struct card *c = d->x->c;
  const char *who = d->x->job.who;
  const struct state *s = d->state;
  const u32 *vs = packet(s, OP_VS), *vf = packet(s, OP_VF);
  if (!shader_of(w, &d->vs, RCS0, VERTEX)) return false;
  d->shades_vertices = on(vs, VS_Enable);
  d->elements_n = 0;
  const bool packs = on(vf, VF_ComponentPackingEnable);
  const u32 *packing = packet(s, OP_VFC);
  d->inputs_n = 0;
  for (u32 i = 0; i < s->elements_n; i++) {
    const u32 *e = s->elements[i];
    if (!on(e, VE_Valid)) continue;
    struct element *to = &d->elements[d->elements_n];
    memset(to, 0, sizeof *to);
    to->buffer = (u32)get(e, VE_VertexBufferIndex);
    to->offset = (u32)get(e, VE_SourceElementOffset);
    to->control[0] = (u8)get(e, VE_Component0Control);
    to->control[1] = (u8)get(e, VE_Component1Control);
    to->control[2] = (u8)get(e, VE_Component2Control);
    to->control[3] = (u8)get(e, VE_Component3Control);
    bool reads = false;
    for (int k = 0; k < 4; k++) reads |= to->control[k] == 1;
    if (reads) {
      to->format = format_of((u32)get(e, VE_SourceElementFormat));
      if (to->format == NULL || to->format->codec != PLAIN || to->format->bits > 256) {
        say(c, WRONG, "%s: vertex element %u has format %x, which vertices can't have", who, i, (u32)get(e, VE_SourceElementFormat));
        to->format = NULL;
      } else
        to->bytes = to->format->bits / 8;
      if (to->buffer >= VERTEX_BUFFERS) {
        say(c, WRONG, "%s: vertex element %u is from buffer %u, and there are 33", who, i, to->buffer);
        to->format = NULL;
      }
    }
    if (to->format != NULL) {
      const u32 *b = s->buffers[to->buffer];
      to->from = get(b, VB_BufferStartingAddress);
      to->size = get(b, VB_BufferSize);
      to->pitch = (u32)get(b, VB_BufferPitch);
      to->null = on(b, VB_NullVertexBuffer);
      to->one = format_is_float(to->format) ? as_bits(1) : 1;
      // Numbers of 32 bits, one after the other, are as a shader has them.
      u32 plain = 0;
      while (plain < 4 && to->format->c[plain].bits == 32 && to->format->c[plain].at == plain * 32 &&
             (to->format->c[plain].type == CH_SF || to->format->c[plain].type == CH_UI || to->format->c[plain].type == CH_SI))
        plain++;
      if (d->fast && plain * 4 == to->bytes && to->format->spread == SPREAD_NONE) to->plain = (u8)plain;
    }
    if (s->instancing[i][0] >> 8 & 1) to->step = most(1, s->instancing[i][1]);
    to->components = packs ? packing[1 + i / 8] >> i % 8 * 4 & 15 : 15;
    for (u32 k = 0; k < 4; k++)
      if ((to->components >> k & 1) && d->inputs_n < sizeof d->inputs) d->inputs[d->inputs_n++] = (u8)(d->elements_n * 4 + k);
    d->elements_n++;
  }
  // Numbers the hardware counts go in place of components (3DSTATE_VF_SGVS, 3DSTATE_VF_SGVS_2).
  const u32 *a = packet(s, OP_SGVS), *b = packet(s, OP_SGVS2);
  d->vertex_id.there = on(a, SGVS_VertexIDEnable);
  d->vertex_id.at = (u8)(get(a, SGVS_VertexIDElementOffset) * 4 + get(a, SGVS_VertexIDComponentNumber));
  d->instance_id.there = on(a, SGVS_InstanceIDEnable);
  d->instance_id.at = (u8)(get(a, SGVS_InstanceIDElementOffset) * 4 + get(a, SGVS_InstanceIDComponentNumber));
  d->xp[0].there = on(b, SGVS2_XP0Enable);
  d->xp[0].at = (u8)(get(b, SGVS2_XP0ElementOffset) * 4 + get(b, SGVS2_XP0ComponentNumber));
  d->xp[1].there = on(b, SGVS2_XP1Enable);
  d->xp[1].at = (u8)(get(b, SGVS2_XP1ElementOffset) * 4 + get(b, SGVS2_XP1ComponentNumber));
  d->xp[2].there = on(b, SGVS2_XP2Enable);
  d->xp[2].at = (u8)(get(b, SGVS2_XP2ElementOffset) * 4 + get(b, SGVS2_XP2ComponentNumber));
  // (One that's there may be past the last element: it's in the entry then all the same.)
  const u32 read = d->shades_vertices ? (u32)get(vs, VS_VertexURBEntryReadLength) * 8 : 0;
  if (d->shades_vertices) {
    const u32 skipped = (u32)get(vs, VS_VertexURBEntryReadOffset) * 8;
    if (skipped >= d->inputs_n) d->inputs_n = 0;
    else if (skipped > 0) {
      d->inputs_n -= skipped;
      memmove(d->inputs, d->inputs + skipped, d->inputs_n);
    }
    if (d->inputs_n > read)
      say(c, WRONG, "%s: vertices have %u components, and 3DSTATE_VS reads %u of them (Vertex URB Entry Read Length %u): the shader's last "
                    "inputs are something else",
          who, d->inputs_n, read, read / 8);
    d->inputs_n = least(d->inputs_n, read);
    if (read == 0) say(c, WRONG, "%s: 3DSTATE_VS reads nothing of its vertices: the length has to be 1 at least, and the card hangs", who);
    if (d->vs.start + d->vs.push_grfs + read > GRFS) {
      say(c, WRONG, "%s: a vertex shader's inputs would go up to register %u", who, d->vs.start + d->vs.push_grfs + read);
      return false;
    }
  }

  // The URB.
  const u32 *u = packet(s, OP_URB);
  d->urb_at = (u32)get(u, URB_VSURBStartingAddressSlice0) * 8192;
  d->urb_entry = ((u32)get(u, URB_VSURBEntryAllocationSize) + 1) * 64;
  d->urb_entries = (u32)get(u, URB_VSNumberOfURBEntriesSlice0);
  return true;
}

/** Index buffers, and what a draw's numbers are. */
static bool index_state(struct draw *d) {
  const u32 *ib = packet(d->state, OP_IB), *vf = packet(d->state, OP_VF);
  d->cut = on(vf, VF_IndexedDrawCutIndexEnable);
  d->cut_index = (u32)get(vf, VF_CutIndex);
  if (!d->indexed) return true;
  const u32 format = (u32)get(ib, IB_IndexFormat);
  d->index_bytes = format > 2 ? 4 : 1u << format;
  d->indices = get(ib, IB_BufferStartingAddress);
  d->index_size = (u32)get(ib, IB_BufferSize);
  if (!was_sent(d->state, OP_IB) || d->indices == 0) {
    say(d->x->c, WRONG, "%s: a draw takes indices, and there's no 3DSTATE_INDEX_BUFFER with any", d->x->job.who);
    return false;
  }
  if (d->indices % d->index_bytes != 0)
    say(d->x->c, WRONG, "%s: indices of %u bytes are at %llx", d->x->job.who, d->index_bytes, (unsigned long long)d->indices);
  return true;
}
static u32 index_at(struct worker *w, struct draw *d, u32 n) {
  if (!d->indexed) return n + d->start;
  const u64 at = ((u64)n + d->start) * d->index_bytes;
  // (Past its end they're 0.)
  if (at + d->index_bytes > d->index_size) return 0;
  const u8 *p = reach_at(&w->reach, d->indices + at, false);
  if (p == NULL) return 0;
  u32 v = 0;
  memcpy(&v, p, d->index_bytes);
  return v;
}

// ---------------------------------------------------------------- vertices

/** A vertex's elements: words, as the shader's to have them. */
static bool fetch(struct worker *w, struct draw *d, u32 index, u32 instance, u32 (*to)[4]) {
  for (u32 i = 0; i < d->elements_n; i++) {
    const struct element *e = &d->elements[i];
    union texel t = {.u = {0, 0, 0, 0}};
    if (e->format != NULL) {
      const u32 n = e->step > 0 ? d->start_instance + instance / e->step : index + (d->indexed ? (u32)d->base : 0);
      const u64 at = (u64)n * e->pitch + e->offset;
      if (!e->null && at + e->bytes <= e->size) {
        const u64 from = e->from + at;
        u8 bytes[32] = {0};
        const u8 *there = from % PAGE + e->bytes <= PAGE ? reach_at(&w->reach, from, false) : bytes;
        if (there == NULL || (there == bytes && !reach_read(&w->reach, from, bytes, e->bytes))) return false;
        if (e->plain > 0) {
          t.u[3] = e->one;
          for (u32 k = 0; k < e->plain; k++) memcpy(&t.u[k], there + k * 4, 4);
        } else {
          if (there != bytes) memcpy(bytes, there, e->bytes);
          texel_decode(e->format, bytes, &t);
        }
      } else if (!e->null) {
        if (d->state->buffers[e->buffer][3] == 0)
          say(d->x->c, WRONG, "%s: vertex element %u is read from buffer %u, whose size is 0: all of it is 0", d->x->job.who, i, e->buffer);
        else
          say(d->x->c, NOTE, "%s: a vertex of buffer %u is beyond its end: 0 is read", d->x->job.who, e->buffer);
      }
    }
    for (int k = 0; k < 4; k++) {
      static const u32 constants[8] = {[3] = 0x3f800000, [4] = 1};
      to[i][k] = e->control[k] == 1 ? t.u[k] : constants[e->control[k]];
    }
  }
  return true;
}
static void counted(struct draw *d, u32 index, u32 instance, u32 (*to)[4]) {
  // (The vertex's number is without the first one's, unless 3DSTATE_VF says so.)
  const bool whole = on(packet(d->state, OP_VF), VF_VertexIDOffsetEnable);
  u32 *at = to[0];
  const u32 n = d->indexed ? index + (whole ? (u32)d->base : 0) : whole ? index : index - d->start;
  if (d->vertex_id.there) at[d->vertex_id.at] = n;
  if (d->instance_id.there) at[d->instance_id.at] = instance;
  for (int i = 0; i < 3; i++)
    if (d->xp[i].there) {
      const u32 *b = packet(d->state, OP_SGVS2);
      u32 v = d->parameters[i];
      if (i == 0 && on(b, SGVS2_XP0SourceSelect)) v = d->indexed ? (u32)d->base : d->start;
      if (i == 1 && on(b, SGVS2_XP1SourceSelect)) v = d->start_instance;
      at[d->xp[i].at] = v;
    }
}

/** A vertex shader's message to the URB: what it writes has to be in the lane's own entry. */
struct vertices {
  struct user user;
  struct draw *d;
};
static bool urb_message(struct card *c, struct thread *t, const struct message *m) {
  const struct vertices *v = t->of;
  const struct draw *d = v->d;
  const u32 desc = m->descriptor, op = desc & 63;
  const bool store = op == 4 || op == 6, masked = op == 2 || op == 6;
  static const u8 counts[8] = {1, 2, 3, 4, 8, 16, 32, 64};
  const u32 n = counts[FIELD(desc, 14, 12)];
  if ((op != 0 && !store && !masked) || (!masked && (desc & 0x8000)) || FIELD(desc, 11, 9) != 2) {
    say(c, UNKNOWN, "%s: a %s's message to the URB (descriptor %08x) isn't one that's known", t->job->who, t->kind, desc);
    return false;
  }
  // (How far on from the handles, in bytes: the extended descriptor's upper 20 bits.)
  const i32 offset = (i32)m->extended >> 12;
  const u32 grfs = (m->width + 15) / 16;
  u32 at = 0;
  for (u32 k = 0; k < (masked ? 4 : n); k++) {
    if (masked && !(desc >> (12 + k) & 1)) continue;
    const u8 *from = m->from_grfs[1] > 0 ? m->from[1] + at * grfs * GRF_BYTES : m->from[0] + (at + 1) * grfs * GRF_BYTES;
    const u32 have = m->from_grfs[1] > 0 ? m->from_grfs[1] : m->from_grfs[0] - grfs;
    if (store ? (at + 1) * grfs > have : (at + 1) * grfs > m->to_grfs) {
      say(c, WRONG, "%s: a %s's message to the URB is for more components than it has registers", t->job->who, t->kind);
      return false;
    }
    for (u32 lane = 0; lane < m->width; lane++) {
      if (!(m->lanes >> lane & 1)) continue;
      u32 handle, word;
      memcpy(&handle, m->from[0] + lane * 4, 4);
      const u32 to = handle + (u32)offset + k * 4;
      if (to % 4 != 0 || to < d->urb_at || to + 4 > d->urb_at + d->batch.vertices_most * d->urb_entry) {
        say(c, WRONG, "%s: a %s %s byte %x of the URB, and its vertices' entries are from %x to %x", t->job->who, t->kind,
            store ? "writes" : "reads", to, d->urb_at, d->urb_at + d->urb_entries * d->urb_entry);
        return false;
      }
      const u32 beyond = (to - d->urb_at) % d->urb_entry;
      if (store && beyond < (u32)offset + k * 4 && (u32)offset + k * 4 >= d->urb_entry)
        say(c, WRONG, "%s: a %s writes byte %u of a vertex, and its entry has %u (3DSTATE_URB_ALLOC_VS): it overwrites another vertex", t->job->who,
            t->kind, (u32)offset + k * 4, d->urb_entry);
      if (store) {
        memcpy(&word, from + lane * 4, 4);
        memcpy(d->urb + to, &word, 4);
      } else {
        memcpy(&word, d->urb + to, 4);
        memcpy(m->to + at * grfs * GRF_BYTES + lane * 4, &word, 4);
      }
    }
    at++;
  }
  return true;
}

/** Fetches and shades sixteen of the batch's vertices, in a thread: what comes of them is in the URB. false: it's to be given up. */
enum { AT_ONCE = 16 };
static bool shade_some(struct worker *w, struct draw *d, u32 first) {
  u32 words[64][4];
  struct vertices of = {{w, &d->vs}, d};
  const u32 n = least(d->batch.vertices - first, AT_ONCE);
  struct thread *t = NULL;
  if (d->shades_vertices) {
    t = thread_begin(w, w->thread, &d->vs, (u32)w->n, (1u << n) - 1);
    t->urb = urb_message;
    t->of = &of;
    grf_given(t, 1, 1);
    memset(t->grf[1], 0, GRF_BYTES);
  }
  const u32 start = d->vs.start + d->vs.push_grfs;
  if (t != NULL) grf_given(t, start, (d->inputs_n + 7) / 8 * 8);
  // (Numbers may be counted into places past the last element.)
  const bool numbers = d->vertex_id.there || d->instance_id.there || d->xp[0].there || d->xp[1].there || d->xp[2].there;
  memset(words, 0, sizeof words);
  for (u32 lane = 0; lane < n; lane++) {
    const u32 at = d->urb_at + (first + lane) * d->urb_entry;
    if (!fetch(w, d, d->batch.vertex[first + lane].index, d->batch.vertex[first + lane].instance, words)) return pool_goes_on(w);
    if (numbers) counted(d, d->batch.vertex[first + lane].index, d->batch.vertex[first + lane].instance, words);
    if (t == NULL) {
      // Without a shader, elements are the vertex as it is: its header, its position and so on.
      memset(d->urb + at, 0, d->urb_entry);
      memcpy(d->urb + at, words, least(d->elements_n * 16, d->urb_entry));
      continue;
    }
    grf_words(t, 1)[lane] = at;
    for (u32 k = 0; k < d->inputs_n; k++) grf_words(t, start + k)[lane] = words[d->inputs[k] / 4][d->inputs[k] % 4];
  }
  return t == NULL || thread_run(w, t, NULL);
}
static void vertices_run(struct worker *w, void *arg) {
  struct draw *d = arg;
  for (u32 n; (n = atomic_fetch_add(&d->batch.next, 1)) * AT_ONCE < d->batch.vertices;)
    if (!pool_goes_on(w) || !shade_some(w, d, n * AT_ONCE)) break;
  pool_goes_on(w);
}
static bool shade_vertices(struct worker *w, struct draw *d) {
  d->shaded_vertices += d->batch.vertices;
  atomic_store(&d->batch.next, 0);
  // (Which of two vertices writes to memory first is only always the same if one of the host's threads does all.)
  const bool alone = on(packet(d->state, OP_VS), VS_AccessesUAV) || !d->fast;
  pool_some(w, vertices_run, d, alone ? 1 : d->batch.vertices / (AT_ONCE * 2));
  return pool_goes_on(w);
}
/** Where vertex v's words are. */
static const u32 *corner(const struct draw *d, u32 v) { return (const u32 *)(void *)(d->urb + d->urb_at + v * d->urb_entry); }

// ---------------------------------------------------------------- stream output

/** Where the next vertex goes in each buffer is in registers; a buffer's command can have them loaded before, and kept in memory after. */
static void stream_from(struct worker *w, struct draw *d) {
  for (u32 b = 0; b < 4; b++) {
    u32 *const sob = (u32 *)packet(&d->x->state, OP_SOB + b) + 1;
    if (!on(sob, SOBB_StreamOffsetWriteEnable)) continue;
    u32 from = (u32)get(sob, SOBB_StreamOffset);
    if (from == ~0u && !reach_read(&w->reach, get(sob, SOBB_StreamOutputBufferOffsetAddress), &from, 4)) return;
    poke(d->x->c, 0x5280 + b * 4, from);
    // (Once for each such command.)
    sob[0] &= ~BIT(SOBB_StreamOffsetWriteEnable);
  }
}
static void stream_out(struct worker *w, struct draw *d) {
  const struct state *s = d->state;
  const u32 *so = packet(s, OP_SO);
  if (!on(so, SO_SOFunctionEnable)) return;
  stream_from(w, d);
  // Without a geometry shader there's stream 0 only.
  const u32 entries = least(s->decls[1] & 255, 128), chosen = s->decls[0] & 15;
  const u32 pitches[4] = {(u32)get(so, SO_Buffer0SurfacePitch), (u32)get(so, SO_Buffer1SurfacePitch), (u32)get(so, SO_Buffer2SurfacePitch),
                          (u32)get(so, SO_Buffer3SurfacePitch)};
  u32 offsets[4];
  for (u32 b = 0; b < 4; b++) offsets[b] = peek(d->x->c, 0x5280 + b * 4);
  // Of a strip every other triangle is turned around, by its first two vertices or its last ones.
  static const u8 orders[3][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}};
  const u32 turned = 1 + on(so, SO_ReorderMode);
  for (u32 i = 0; i < d->batch.n; i++) {
    const u32 corners = d->batch.one[i].corners;
    const u8 *const order = orders[d->batch.one[i].odd ? turned : 0];
    d->wanted[0]++;
    bool room = true;
    for (u32 b = 0; b < 4; b++) {
      if (!(chosen >> b & 1)) continue;
      const u32 *sob = packet(s, OP_SOB + b) + 1;
      if (!on(sob, SOBB_SOBufferEnable) || (u64)offsets[b] + corners * pitches[b] > (get(sob, SOBB_SurfaceSize) + 1) * 4) room = false;
    }
    if (!room) continue;
    d->streamed[0]++;
    for (u32 v = 0; v < corners; v++) {
      const u32 *from = corner(d, d->batch.one[i].v[order[v]]);
      u32 at[4] = {0};
      for (u32 e = 0; e < entries; e++) {
        const u32 decl = s->decls[2 + e * 2] & 0xffff;
        const u32 b = (u32)get(&decl, SOE_OutputBufferSlot), slot = (u32)get(&decl, SOE_RegisterIndex);
        const u32 *sob = packet(s, OP_SOB + b) + 1;
        for (u32 k = 0; k < 4; k++) {
          if (!(decl >> k & 1)) continue;
          if (!on(&decl, SOE_HoleFlag) && on(sob, SOBB_SOBufferEnable) && slot * 16 + k * 4 + 4 <= d->urb_entry)
            reach_write(&w->reach, get(sob, SOBB_SurfaceBaseAddress) + offsets[b] + v * pitches[b] + at[b], &from[slot * 4 + k], 4);
          at[b] += 4;
        }
      }
    }
    for (u32 b = 0; b < 4; b++)
      if (chosen >> b & 1) offsets[b] += corners * pitches[b];
  }
  for (u32 b = 0; b < 4; b++) {
    const u32 *sob = packet(s, OP_SOB + b) + 1;
    poke(d->x->c, 0x5280 + b * 4, offsets[b]);
    if (on(sob, SOBB_StreamOutputBufferOffsetAddressEnable)) reach_write(&w->reach, get(sob, SOBB_StreamOutputBufferOffsetAddress), &offsets[b], 4);
  }
}

// ---------------------------------------------------------------- primitives

/** So many primitives are set up by one before it looks whether there are more. */
enum { SOME = 32 };
static void set_up_run(struct worker *w, void *arg) {
  struct draw *d = arg;
  for (u32 n; (n = atomic_fetch_add(&d->batch.next, 1)) * SOME < d->batch.n;)
    for (u32 i = n * SOME; i < (n + 1) * SOME && i < d->batch.n; i++) d->batch.there[i] = raster_set_up(w, d, i, i) != 0;
  atomic_fetch_add(&d->clipped_in, w->count.clipped_in);
  atomic_fetch_add(&d->clipped_out, w->count.clipped_out);
  w->count.clipped_in = w->count.clipped_out = 0;
}
static bool flush_batch(struct worker *w, struct draw *d) {
  if (d->batch.n > 0) {
    if (!shade_vertices(w, d)) return false;
    d->primitives += d->batch.n;
    stream_out(w, d);
    if (on(packet(d->state, OP_SO), SO_RenderingDisable)) d->batch.ready = 0;
    else if (get(d->raster, RAS_FrontFaceFillMode) == 0 && get(d->raster, RAS_BackFaceFillMode) == 0) {
      // Each has its place, whoever sets it up.
      atomic_store(&d->batch.next, 0);
      d->batch.ready = d->batch.n;
      pool_some(w, set_up_run, d, d->fast ? d->batch.n / (SOME * 2) : 1);
      raster_draw(w, d);
    } else {
      // Outlines: how many come of one isn't known before.
      d->batch.ready = 0;
      for (u32 i = 0; i < d->batch.n; i++) {
        const u32 more = raster_set_up(w, d, i, d->batch.ready);
        for (u32 k = 0; k < more; k++) d->batch.there[d->batch.ready++] = true;
        if (d->batch.ready <= READY - EDGES) continue;
        raster_draw(w, d);
        d->batch.ready = 0;
      }
      d->clipped_in += w->count.clipped_in;
      d->clipped_out += w->count.clipped_out;
      w->count.clipped_in = w->count.clipped_out = 0;
      raster_draw(w, d);
    }
  }
  d->batch.n = d->batch.vertices = 0;
  memset(d->batch.table, 0, sizeof d->batch.table);
  return pool_goes_on(w);
}
/** The batch's number of a vertex: the one it has already, or a new one. */
static u16 vertex_of(struct draw *d, u32 index, u32 instance) {
  u32 h = (index * 2654435761u ^ instance * 40503u) >> 19;
  for (;; h = (h + 1) % COUNT(d->batch.table)) {
    const u16 v = d->batch.table[h];
    if (v == 0) break;
    if (d->batch.vertex[v - 1].index == index && d->batch.vertex[v - 1].instance == instance) return (u16)(v - 1);
  }
  const u32 n = d->batch.vertices++;
  d->batch.vertex[n].index = index;
  d->batch.vertex[n].instance = instance;
  d->batch.table[h] = (u16)(n + 1);
  return (u16)n;
}
static bool add(struct worker *w, struct draw *d, const u32 *v, u32 corners, u32 provoking, bool odd, u32 id, u32 instance) {
  if (d->batch.n == PRIMS || d->batch.vertices + 3 > d->batch.vertices_most)
    if (!flush_batch(w, d)) return false;
  u16 at[3] = {0};
  for (u32 i = 0; i < corners; i++) at[i] = vertex_of(d, v[i], instance);
  const u32 n = d->batch.n++;
  for (int i = 0; i < 3; i++) d->batch.one[n].v[i] = at[i];
  d->batch.one[n].corners = (u8)corners;
  d->batch.one[n].provoking = (u8)least(provoking, corners - 1);
  d->batch.one[n].odd = odd;
  d->batch.one[n].rectangle = d->topology == RECTANGLES;
  d->batch.one[n].id = id;
  d->batch.one[n].inner = 0;
  d->batch.one[n].last = d->topology == LINES || d->topology == LINES_ADJACENT;
  return true;
}
/** The one that was added last has such edges in its polygon's inside. */
static bool inner(struct draw *d, u8 edges) {
  d->batch.one[d->batch.n - 1].inner = edges;
  return true;
}
/** One instance's vertices, in their order, as primitives. */
static bool assemble(struct worker *w, struct draw *d, u32 instance) {
  // (Six of them for those with neighbours, and the last four of all others.)
  u32 v[4] = {0}, six[6] = {0}, first = 0, n = 0, id = 0;
  const u32 t = d->topology;
  const u32 tri = d->provoking, fan = d->provoking_fan, line = d->provoking_line;
  for (u32 i = 0; i <= d->count; i++) {
    if (i % 1024 == 1023 && !pool_goes_on(w)) return false;
    const bool ends = i == d->count;
    const u32 x = ends ? 0 : index_at(w, d, i);
    if (ends || (d->cut && d->indexed && x == d->cut_index)) {
      if ((t == LINE_STRIP && n > 1) || (t == LINE_STRIP_ADJACENT && n > 3)) d->batch.one[d->batch.n - 1].last = true;
      if (t == POLYGON && n > 2) d->batch.one[d->batch.n - 1].inner &= 3;
      if (t == LINE_LOOP && n > 1 && !add(w, d, (u32[]){v[(n - 1) % 4], first}, 2, line, false, id++, instance)) return false;
      n = 0;
      continue;
    }
    bool good = true;
    v[n % 4] = x;
    if (n == 0) first = x;
    n++;
    const u32 a = v[(n + 1) % 4], b = v[(n + 2) % 4], c = v[(n + 3) % 4], z = v[n % 4];
    switch (t) {
    case POINTS:
    case POINTS_BACK: good = add(w, d, &x, 1, 0, false, id++, instance); break;
    case LINES:
      if (n % 2 == 0) good = add(w, d, (u32[]){b, c}, 2, line, false, id++, instance);
      break;
    case LINE_STRIP:
    case LINE_LOOP:
      if (n >= 2) good = add(w, d, (u32[]){b, c}, 2, line, false, id++, instance);
      break;
    case LINES_ADJACENT:
      if (n % 4 == 0) good = add(w, d, (u32[]){a, b}, 2, line, false, id++, instance);
      break;
    case LINE_STRIP_ADJACENT:
      if (n >= 4) good = add(w, d, (u32[]){a, b}, 2, line, false, id++, instance);
      break;
    case TRIANGLES:
    case RECTANGLES:
      if (n == 3) {
        good = add(w, d, (u32[]){a, b, c}, 3, tri, false, id++, instance);
        n = 0;
      }
      break;
    case TRIANGLE_STRIP:
    case STRIP_REVERSED:
      if (n >= 3) good = add(w, d, (u32[]){a, b, c}, 3, tri, (n % 2 == 0) != (t == STRIP_REVERSED), id++, instance);
      break;
    // Only a geometry shader sees the neighbours: here it's every other vertex.
    case TRIANGLES_ADJACENT:
      six[(n - 1) % 6] = x;
      if (n % 6 == 0) good = add(w, d, (u32[]){six[0], six[2], six[4]}, 3, tri, false, id++, instance);
      break;
    case TRIANGLE_STRIP_ADJACENT:
      if (n % 2 == 1) {
        memmove(&six[0], &six[1], 8);
        six[2] = x;
        if (n >= 5) good = add(w, d, six, 3, tri, n / 2 % 2 == 1, id++, instance);
      }
      break;
    case FAN:
    case 22:
      if (n >= 3) good = add(w, d, (u32[]){first, b, c}, 3, fan, false, id++, instance);
      break;
    case POLYGON:
      if (n >= 3) good = add(w, d, (u32[]){first, b, c}, 3, 0, false, id++, instance) && inner(d, n == 3 ? 4 : 5);
      break;
    case QUADS:
      if (n % 4 == 0) {
        // (A polygon from its last vertex on, whose color is the whole one's whatever the state says: iris has it so that quads don't follow that.)
        good = add(w, d, (u32[]){c, z, a}, 3, 0, false, id, instance) && inner(d, 4) && add(w, d, (u32[]){c, a, b}, 3, 0, false, id, instance) &&
               inner(d, 1);
        id++;
      }
      break;
    case QUAD_STRIP:
      if (n >= 4 && n % 2 == 0) {
        good = add(w, d, (u32[]){c, b, z}, 3, 0, false, id, instance) && inner(d, 4) && add(w, d, (u32[]){c, z, a}, 3, 0, false, id, instance) &&
               inner(d, 1);
        id++;
      }
      break;
    default:
      say(d->x->c, d->topology >= PATCHES ? UNKNOWN : WRONG, "%s: primitives of topology %u aren't drawn here", d->x->job.who, t);
      return true;
    }
    if (!good) return false;
  }
  return true;
}

// ---------------------------------------------------------------- draws

static void counts(struct draw *d) {
  struct card *c = d->x->c;
  const struct {
    u32 at;
    u64 more;
    bool there;
  } all[] = {
      {0x2310, d->vertices, on(packet(d->state, OP_VFS), VFS_StatisticsEnable)},
      {0x2318, d->primitives, on(packet(d->state, OP_VFS), VFS_StatisticsEnable)},
      {0x2320, d->shaded_vertices, on(packet(d->state, OP_VS), VS_StatisticsEnable)},
      {0x2338, d->clipped_in, on(d->clip, CLIP_StatisticsEnable)},
      {0x2340, d->clipped_out, on(d->clip, CLIP_StatisticsEnable)},
      {0x2348, d->shaded, on(d->wm, WM_StatisticsEnable)},
      {0x2350, d->passed, on(d->wm, WM_StatisticsEnable)},
      {0x5200, d->streamed[0], true},
      {0x5240, d->wanted[0], true},
  };
  for (u32 i = 0; i < COUNT(all); i++) {
    if (!all[i].there || all[i].more == 0) continue;
    const u64 now = (peek(c, all[i].at) | (u64)peek(c, all[i].at + 4) << 32) + all[i].more;
    poke(c, all[i].at, (u32)now);
    poke(c, all[i].at + 4, (u32)(now >> 32));
  }
  d->vertices = d->primitives = d->shaded_vertices = d->clipped_in = d->clipped_out = d->shaded = d->passed = d->streamed[0] = d->wanted[0] = 0;
}

/** What's the same for all primitives of a draw. */
static bool primitive_state(struct worker *w, struct draw *d) {
  const struct state *s = d->state;
  d->clip = packet(s, OP_CLIP);
  d->sf = packet(s, OP_SF);
  d->raster = packet(s, OP_RAS);
  d->wm = packet(s, OP_WM);
  d->sbe = packet(s, OP_SBE);
  d->swizzle = packet(s, OP_SWIZ);
  d->divides = !on(d->clip, CLIP_PerspectiveDivideDisable);
  d->transforms = on(d->sf, SF_ViewportTransformEnable);
  d->provoking = (u32)get(d->sf, SF_TriangleStripListProvokingVertexSelect);
  d->provoking_line = (u32)get(d->sf, SF_LineStripListProvokingVertexSelect);
  d->provoking_fan = (u32)get(d->sf, SF_TriangleFanProvokingVertexSelect);
  const u32 *vs = packet(s, OP_VS);
  d->clip_planes = on(d->clip, CLIP_ForceUserClipDistanceClipTestEnableBitmask) ? (u32)get(d->clip, CLIP_UserClipDistanceClipTestEnableBitmask)
                                                                                 : (u32)get(vs, VS_UserClipDistanceClipTestEnableBitmask);
  d->cull_planes = on(d->clip, CLIP_ForceUserClipDistanceCullTestEnableBitmask) ? (u32)get(d->clip, CLIP_UserClipDistanceCullTestEnableBitmask)
                                                                                : (u32)get(vs, VS_UserClipDistanceCullTestEnableBitmask);
  const u32 n = least((u32)get(d->clip, CLIP_MaximumVPIndex), 15) + 1;
  const u64 dynamic = get(packet(s, OP_SBA), SBA_DynamicStateBaseAddress);
  u32 words[16];
  const u64 vp = dynamic + get(packet(s, OP_VSF), VSF_SFClipViewportPointer), cc = dynamic + get(packet(s, OP_VCC), VCC_CCViewportPointer),
            sr = dynamic + get(packet(s, OP_SCP), SCP_ScissorRectPointer);
  const bool scissors = on(d->raster, RAS_ScissorRectangleEnable);
  for (u32 i = 0; i < n; i++) {
    if (!reach_read(&w->reach, vp + i * 64, d->viewports[i], 64) || !reach_read(&w->reach, cc + i * 8, d->depths[i], 8)) return false;
    d->scissors[i][0] = d->scissors[i][1] = 0;
    d->scissors[i][2] = d->scissors[i][3] = 0x10000;
    if (!scissors) continue;
    if (!reach_read(&w->reach, sr + i * 8, words, 8)) return false;
    d->scissors[i][0] = (i32)get(words, SR_ScissorRectangleXMin);
    d->scissors[i][1] = (i32)get(words, SR_ScissorRectangleYMin);
    d->scissors[i][2] = (i32)get(words, SR_ScissorRectangleXMax) + 1;
    d->scissors[i][3] = (i32)get(words, SR_ScissorRectangleYMax) + 1;
  }
  const u32 *r = packet(s, OP_DR);
  d->rectangle[0] = (i32)get(r, DR_ClippedDrawingRectangleXMin);
  d->rectangle[1] = (i32)get(r, DR_ClippedDrawingRectangleYMin);
  d->rectangle[2] = (i32)get(r, DR_ClippedDrawingRectangleXMax) + 1;
  d->rectangle[3] = (i32)get(r, DR_ClippedDrawingRectangleYMax) + 1;
  // What pixels get of vertices, two slots of 16 bytes to each number.
  d->attributes = least((u32)get(d->sbe, SBE_NumberOfSFOutputAttributes), ATTRIBUTES);
  d->components = 0;
  for (u32 i = 0; i < d->attributes; i++) {
    static const u8 parts[] = {0, 2, 3, 4};
    d->components += d->parts[i] = parts[d->sbe[4 + i / 16] >> i % 16 * 2 & 3];
  }
  d->first_slot = on(d->sbe, SBE_ForceVertexURBEntryReadOffset) ? (u32)get(d->sbe, SBE_VertexURBEntryReadOffset) * 2
                                                                : (u32)get(vs, VS_VertexURBEntryOutputReadOffset) * 2;
  d->slots = on(d->sbe, SBE_ForceVertexURBEntryReadLength) ? (u32)get(d->sbe, SBE_VertexURBEntryReadLength) * 2
                                                           : (u32)get(vs, VS_VertexURBEntryOutputLength) * 2;
  if (d->attributes > 0 && (d->first_slot + d->slots) * 16 > d->urb_entry)
    say(d->x->c, WRONG, "%s: 3DSTATE_SBE reads up to byte %u of a vertex, and its URB entry has %u (3DSTATE_URB_ALLOC_VS)", d->x->job.who,
        (d->first_slot + d->slots) * 16, d->urb_entry);
  raster_state(d);
  return true;
}

static struct draw *draw_new(void) {
  struct draw *d = calloc(1, sizeof *d);
  d->urb = calloc(1, 1 << 20);
  d->vs.push = malloc(PUSH_MOST);
  d->ps[0].push = malloc(PUSH_MOST);
  d->ps[1].push = malloc(PUSH_MOST);
  d->batch.prims = malloc(READY * sizeof *d->batch.prims);
  d->batch.setup = malloc(READY * sizeof *d->batch.setup);
  if (d->urb == NULL || d->batch.prims == NULL || d->batch.setup == NULL) bug("no memory for a draw");
  return d;
}

/** One draw, with its numbers in place. */
static bool draw_one(struct worker *w, struct draw *d) {
  if (d->count == 0 || d->instances == 0) return true;
  if (!index_state(d)) return true;
  d->x->c->draws++;
  d->vertices += (u64)d->count * d->instances;
  for (u32 i = 0; i < d->instances; i++)
    if (!assemble(w, d, i)) return false;
  return flush_batch(w, d);
}
void draw_run(struct worker *w, void *arg) {
  const struct request *q = arg;
  const u32 *p = q->words;
  struct context *x = w->x;
  struct card *c = x->c;
  // (One draw at a time, so one of these is enough; it's too large to be made each time.)
  static struct draw *kept;
  if (kept == NULL) kept = draw_new();
  struct draw *d = kept;
  d->x = x;
  d->state = &x->state;
  d->fast = fast_there() && !pool_slowly(x->pool);
  d->passed = d->shaded = 0;
  d->batch.n = d->batch.vertices = 0;
  memset(d->batch.table, 0, sizeof d->batch.table);
  d->topology = (u32)get(packet(d->state, OP_VFT), VFT_PrimitiveTopologyType);
  if (on(p, PRIM_PredicateEnable) && !(peek(c, 0x2418) & 1)) return;
  if (!vertex_state(w, d) || !primitive_state(w, d) || !pixel_state(w, d)) return;
  d->batch.vertices_most = least(least(d->urb_entries, VERTICES), ((1 << 20) - least(d->urb_at, 1 << 20)) / d->urb_entry);
  if (d->batch.vertices_most < 3) return;
  eu_look(c);
  if (p[0] >> 16 == OP_PRIM) {
    d->indexed = on(p, PRIM_VertexAccessType);
    if (on(p, PRIM_IndirectParameterEnable)) {
      d->count = peek(c, R_COUNT);
      d->start = peek(c, R_START);
      d->instances = peek(c, R_INSTANCES);
      d->start_instance = peek(c, R_FIRST_INSTANCE);
      d->base = (i32)peek(c, R_BASE);
      for (u32 i = 0; i < 3; i++) d->parameters[i] = peek(c, R_XP0 + i * 4);
    } else {
      d->count = (u32)get(p, PRIM_VertexCountPerInstance);
      d->start = (u32)get(p, PRIM_StartVertexLocation);
      d->instances = (u32)get(p, PRIM_InstanceCount);
      d->start_instance = (u32)get(p, PRIM_StartInstanceLocation);
      d->base = whole(p, PRIM_BaseVertexLocation);
      const bool more = on(p, PRIM_ExtendedParametersPresent) && q->n >= 10;
      for (u32 i = 0; i < 3; i++) d->parameters[i] = more ? p[7 + i] : 0;
    }
    draw_one(w, d);
  } else {
    // EXECUTE_INDIRECT_DRAW: as many as a buffer has, or as another says.
    const u32 format = (u32)get(p, EDR_ArgumentFormat);
    u32 n = (u32)get(p, EDR_MaxCount), said;
    if (on(p, EDR_CountBufferIndirectEnable)) {
      if (!reach_read(&w->reach, get(p, EDR_CountBufferAddress), &said, 4)) {
        pool_goes_on(w);
        return;
      }
      n = least(n, said);
    }
    if (format > 1) {
      say(c, UNKNOWN, "%s: EXECUTE_INDIRECT_DRAW for meshes: nothing's drawn", x->job.who);
      return;
    }
    const u32 *stride = packet(d->state, OP_SBS);
    const u32 bytes = on(stride, SBS_ByteStrideEnable) ? stride[1] & ~3u : format == 1 ? 20 : 16;
    d->indexed = format == 1;
    for (u32 i = 0; i < n && pool_goes_on(w); i++) {
      u32 a[5] = {0};
      if (!reach_read(&w->reach, get(p, EDR_ArgumentBufferStartAddress) + (u64)i * bytes, a, d->indexed ? 20 : 16)) break;
      d->count = a[0];
      d->instances = a[1];
      d->start = a[2];
      d->base = d->indexed ? (i32)a[3] : 0;
      d->start_instance = d->indexed ? a[4] : a[3];
      d->parameters[0] = d->indexed ? a[3] : a[2];
      d->parameters[1] = d->start_instance;
      d->parameters[2] = i;
      if (!draw_one(w, d)) break;
    }
  }
  pool_goes_on(w);
  counts(d);
}
