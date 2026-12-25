// Messages to typed memory (TGM): texels of surfaces, read, written and
// changed at once by their places. By brw_lower_logical_sends.cpp: a register
// for each sixteen lanes with U, V and R, then the data likewise.
#include "render.h"

enum { LOAD_SOME = 2, STORE_SOME = 6, FIRST_ATOMIC = 8, LAST_ATOMIC = 26, FENCE = 31 };
enum { BY_BINDLESS = 1, BY_STATE = 2, BY_TABLE = 3 };

/** An atomic operation's result; op as in enum lsc_opcode (gen_enums.h). */
static u32 changed(u32 op, u32 was, u32 a, u32 b) {
  const float f = as_float(was), g = as_float(a);
  switch (op) {
  case 8: return was + 1;
  case 9: return was - 1;
  case 10: return was;
  case 11: return a;
  case 12: return was + a;
  case 13: return was - a;
  case 14: return (i32)was < (i32)a ? was : a;
  case 15: return (i32)was > (i32)a ? was : a;
  case 16: return was < a ? was : a;
  case 17: return was > a ? was : a;
  case 18: return was == a ? b : was;
  case 19: return as_bits(f + g);
  case 20: return as_bits(f - g);
  case 21: return f != f || g < f ? a : was;
  case 22: return f != f || g > f ? a : was;
  case 23: return f == g ? b : was;
  case 24: return was & a;
  case 25: return was | a;
  default: return was ^ a;
  }
}

static bool typed(struct card *c, struct thread *t, const struct message *m, bool at_once) {
  const struct user *user = t->of;
  struct worker *w = user->w;
  const char *who = t->job->who;
  const u32 desc = m->descriptor, op = desc & 63, how = FIELD(desc, 30, 29), size = FIELD(desc, 11, 9);
  const bool atomic = op >= FIRST_ATOMIC && op <= LAST_ATOMIC, store = op == STORE_SOME;
  if (op == FENCE) return true;
  if (op != LOAD_SOME && !store && !atomic) {
    say(c, op == 49 || op == 50 ? WRONG : UNKNOWN, "%s: a %s's typed message %u (descriptor %08x) isn't one that this card has", who, t->kind, op, desc);
    return false;
  }
  if (FIELD(desc, 8, 7) != 2 || (size != 2 && !(atomic && size == 3))) {
    say(c, UNKNOWN, "%s: a %s's typed message has addresses or data of a size that isn't known (descriptor %08x)", who, t->kind, desc);
    return false;
  }
  if (how == 0) {
    say(c, WRONG, "%s: a %s's typed message has no surface (its address type is flat)", who, t->kind);
    return false;
  }
  // (All of the extended descriptor's upper bits are the offset of a state, wherever it's from.)
  struct message of = *m;
  of.bindless = how == BY_BINDLESS;
  const struct surface *s = how == BY_STATE ? surface_in(w, user->shader, user->shader->surfaces + (m->extended & ~63u), "image")
                                            : surface_by(w, user->shader, &of, m->extended >> 24, "image");
  if (s == NULL && w->reach.faulted) return false;
  bool there = s != NULL && s->format != NULL && s->type != TYPE_NULL && s->type != TYPE_SCRATCH && s->format->codec == PLAIN && s->bytes <= 16;
  if (there && s->samples > 1) {
    say(c, WRONG, "%s: a %s's typed message is to a surface of %u samples, which Xe2 can't (Xe3 can): each sample has to be a layer", who, t->kind, s->samples);
    there = false;
  }
  const u32 grfs = (m->width + 15) / 16, wide = size == 3 ? 2 : 1;
  const u32 mask = atomic ? 1 : FIELD(desc, 15, 12);
  // The payload: so many coordinates, and then what's written. Usually each has a part of the message for itself, but a load's
  // coordinates may be in both of them (brw_opt_split_sends()).
  const u32 parts = atomic ? (op == 18 || op == 23 ? 2 : op == 8 || op == 9 || op == 10 ? 0 : 1) : store ? (u32)__builtin_popcount(mask) : 0;
  const u32 all_grfs = m->from_grfs[0] + m->from_grfs[1], data = parts * grfs * wide;
  if (all_grfs < data + grfs) {
    say(c, WRONG, "%s: a %s's typed message has %u registers, and it needs %u for its data alone: the card hangs", who, t->kind, all_grfs, data);
    return false;
  }
  const u32 given = (all_grfs - data) / grfs;
  const u8 *at_grf[2 * GRFS / 16];
  for (u32 k = 0; k < given + parts * wide && k < COUNT(at_grf); k++)
    at_grf[k] = k * grfs < m->from_grfs[0] ? m->from[0] + k * grfs * GRF_BYTES : m->from[1] + (k * grfs - m->from_grfs[0]) * GRF_BYTES;
  if (m->to != NULL && m->to_grfs < (atomic ? grfs * wide : (u32)__builtin_popcount(mask) * grfs)) {
    say(c, WRONG, "%s: a %s's typed message has %u registers for what it reads, which are too few", who, t->kind, m->to_grfs);
    return false;
  }
  if (atomic && there && s->bytes != 4u * wide) {
    say(c, WRONG, "%s: a %s's typed atomic is of %u bits, and the surface's format is %s", who, t->kind, 32 * wide, s->format->name);
    there = false;
  }
  if (atomic && size == 3 && there) {
    say(c, UNKNOWN, "%s: typed atomics of 64 bits aren't there: nothing's done", who);
    there = false;
  }
  if (there && (store || atomic)) written_to_once(w, s, s->type == TYPE_3D ? 0 : s->first_layer, s->first_level, true);
  if (at_once && there && !atomic && (store || m->to != NULL) && m->width % 8 == 0) {
    static const u8 nothing[2 * GRF_BYTES];
    struct typed all = {.w = w, .s = s, .to = m->to, .apart = grfs * GRF_BYTES, .width = m->width, .lanes = m->lanes, .mask = mask, .store = store};
    for (u32 k = 0; k < 3; k++) all.at[k] = k < given ? at_grf[k] : nothing;
    for (u32 k = 0, n = 0; k < 4; k++)
      if (store && (mask >> k & 1)) all.from[k] = at_grf[given + n++];
    if (typed_lanes(&all)) return true;
  }
  for (u32 l = 0; l < m->width; l++) {
    if (!(m->lanes >> l & 1)) continue;
    u32 at[3] = {0};
    for (u32 k = 0; k < 3 && k < given; k++) memcpy(&at[k], at_grf[k] + l * 4, 4);
    union texel e = {.u = {0, 0, 0, 0}};
    bool in = false;
    u32 z = 0;
    if (there && s->type == TYPE_BUFFER) in = at[0] < s->width;
    else if (there) {
      const u32 level = s->first_level;
      if (s->type == TYPE_1D) z = given > 1 && s->array ? at[1] : 0, at[1] = 0;
      else if (s->type == TYPE_3D || s->array || s->type == TYPE_CUBE) z = at[2];
      in = at[0] < minified(s->width, level) && at[1] < minified(s->height, level) && z < (s->type == TYPE_3D ? minified(s->depth, level) : s->layers);
      if (s->type != TYPE_3D) z += s->first_layer;
      else z += s->first_layer;
    }
    u8 bytes[16] = {0};
    if (in) {
      const u64 to = s->type == TYPE_BUFFER ? s->base + (u64)at[0] * s->pitch : surface_at(s, at[0], at[1], z, s->first_level, 0, 0);
      // (A texel's bytes are next to each other in every tiling, but may be over the end of a page in a buffer.)
      if (atomic) {
        u32 a = 0, b = 0;
        if (parts > 0) memcpy(&a, at_grf[given] + l * 4, 4);
        if (parts > 1) memcpy(&b, at_grf[given + wide] + l * 4, 4);
        // (Of an address that's no multiple of four, which a state may have by mistake, the lowest bits don't count.)
        u32 *here = (u32 *)(void *)reach_at(&w->reach, to & ~3ull, true);
        if (here == NULL) return false;
        u32 old = __atomic_load_n(here, __ATOMIC_SEQ_CST);
        while (!__atomic_compare_exchange_n(here, &old, changed(op, old, a, b), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        e.u[0] = old;
      } else if (store) {
        const bool all = s->plain && mask == 15;
        u32 n = 0, has = 0;
        for (u32 k = 0; k < 4; k++) {
          if (!(mask >> k & 1)) continue;
          memcpy(&e.u[k], at_grf[given + n++] + l * 4, 4);
          has |= 1u << k;
        }
        if (!all && !reach_read(&w->reach, to, bytes, s->bytes)) return false;
        texel_encode(s->format, &e, bytes, has);
        if (!reach_write(&w->reach, to, bytes, s->bytes)) return false;
      } else {
        if (!reach_read(&w->reach, to, bytes, s->bytes)) return false;
        texel_decode(s->format, bytes, &e);
      }
    }
    if (m->to == NULL || store) continue;
    u32 n = 0;
    for (u32 k = 0; k < 4; k++)
      if (mask >> k & 1) memcpy(m->to + n++ * grfs * GRF_BYTES + l * 4, &e.u[k], 4);
  }
  return !w->reach.faulted;
}

bool typed_slow(struct card *c, struct thread *t, const struct message *m) { return typed(c, t, m, false); }
bool typed_message(struct card *c, struct thread *t, const struct message *m) {
#ifdef __x86_64__
  static int newer = -1;
  if (newer < 0) newer = __builtin_cpu_supports("x86-64-v3") != 0;
  return typed(c, t, m, newer);
#else
  return typed(c, t, m, false);
#endif
}
