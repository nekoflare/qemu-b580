// Arithmetic as x86-64 code, eight lanes at a time: what eu_lanes.h does by
// calls. It has to come to the same as eu_slow.c, to the last bit.
//
// The thread's registers are chunks of 32 bytes, which are held in the host's
// registers for as long as there's room: what's written goes to memory at the
// end of a block, or when room is needed, and never if it's written over
// before. Where not all lanes run, a register has right numbers for those that
// do ("partial"), and only when it goes to memory they're put between the
// others: so that what's only there for a while needs none of that.
#include "eu_jit.h"
#ifdef __x86_64__

#define CR_HALVES(j) ((j)->cr0 & CR_KEEP_HF)

// ------------------------------------------------------------------ planning

/** Chunks that may be held: general registers and accumulators. Others change by other ways. */
static bool held(u32 at, u32 bytes) { return at + bytes <= ARF0 + ACC_HIGH; }
static bool logic(u32 op) { return op == OP_AND || op == OP_OR || op == OP_XOR || op == OP_NOT; }
static bool same_bits(const void *all, u32 size) {
  const u8 *const b = all;
  return memcmp(b, b + size, 128 - size) == 0;
}

static bool plan_source(struct plan *p, u32 k) {
  const struct step *const s = p->s;
  const struct operand *const o = &s->i.src[k];
  const struct input *const in = &s->src[k];
  const u32 size = type_size(o->type), lanes = s->i.lanes, each = p->sort == LONG ? 8 : 4;
  if (in->all != NULL) {
    p->from[k] = H_CONST;
    if (!same_bits(in->all, each)) p->even = false;
    return !o->negate && !o->abs;
  }
  if (o->type == BF) return false;
  if (lanes == 1) {
    p->from[k] = H_LANE;
    return p->sort != LONG || size >= 4;
  }
  if (in->where == NULL && in->stride == 0) {
    p->from[k] = H_ONE;
    return p->sort != LONG || size >= 4;
  }
  p->even = false;
  if (!held(in->at, 1)) return false;
  if (in->where == NULL && in->stride == size) {
    if (size == each) p->from[k] = in->at % CHUNK == 0 ? H_CHUNKS : H_NEAR;
    else if (size == 4 && p->sort == LONG) p->from[k] = H_DWORDS;
    else if (size == 2 && p->sort != LONG) p->from[k] = H_WORDS;
    else if (size == 1 && p->sort == WHOLE) p->from[k] = H_BYTES;
    else return false;
    return (p->from[k] != H_DWORDS && p->from[k] != H_WORDS) || in->at % 16 == 0;
  }
  if (in->where == NULL && in->stride == 4 && size < 4 && p->sort == WHOLE && (in->at & ~3u) % CHUNK == 0) {
    p->from[k] = H_PART;
    return true;
  }
  if (p->sort == LONG) return false;
  bool each_eight = in->where != NULL;
  for (u32 n = 0; n < lanes && each_eight; n++) each_eight = in->where[n] == in->where[n & ~7u];
  if (each_eight) {
    p->from[k] = H_EACH;
    return true;
  }
  if (size != 4) return false;
  p->from[k] = H_PICK;
  for (u32 n = 0; n < lanes; n++) {
    const u32 first = in->where != NULL ? in->where[n & ~7u] : in->at + (n & ~7u) * in->stride;
    const u32 at = in->where != NULL ? in->where[n] : in->at + n * in->stride;
    if (at / CHUNK != first / CHUNK || at % 4 != 0) return false;
  }
  return true;
}
static bool plan_result(struct plan *p) {
  const struct step *const s = p->s;
  const struct operand *const d = &s->i.dst;
  const u32 size = type_size(d->type);
  p->to_at = s->to;
  if (d->file == ARF && d->nr >> 4 == A_NULL) p->to = H_NOWHERE;
  else if (d->type == BF) return false;
  else if (s->i.lanes == 1) p->to = H_LANE;
  else if (size == 1 || !held(s->to, 1)) return false;
  else if (s->to_stride == size && size >= 4) {
    p->to = s->to % CHUNK == 0 ? H_CHUNKS : H_NEAR;
    if (p->to == H_NEAR && size == 8) return false;
    // (Of 64 bits a compare gives eu_fast.c nothing either.)
    if (size == 8 && p->sort != LONG) return false;
  } else if (s->to_stride == size && size == 2 && p->sort != LONG) {
    p->to = H_WORDS;
    return s->to % 16 == 0;
  } else if (s->to_stride == 4 && size == 2 && p->sort != LONG && (s->to & ~3u) % CHUNK == 0) p->to = H_PART;
  else return false;
  return true;
}
/** 32 bits by 16 (or by 32) into the accumulator, or what's put to that. */
static bool plan_wide(struct plan *p, u32 grfs) {
  struct step *const s = p->s;
  const struct inst *const i = &s->i;
  if (!s->wide) return false;
  if (i->lanes != 16 && i->lanes != 8) return false;
  if (i->saturate || i->cond != C_NONE || i->predicate != P_NONE || i->first % 16 != 0 || i->dst.indirect || s->half != NULL) return false;
  p->sort = WIDE;
  i32 end;
  const struct operand *const d = &i->dst;
  if (d->hstride != 1 || (d->type != D && d->type != UD)) return false;
  if (i->op == OP_MUL && (d->file != ARF || d->nr != A_ACC << 4 || d->sub != 0)) return false;
  if (d->file == ARF && d->nr >> 4 == A_NULL) p->to = H_NOWHERE;
  else {
    const i32 at = eu_place(d, grfs, &end);
    if (at < 0 || at % CHUNK != 0 || at + i->lanes * 4 > end || (i->op != OP_MUL && d->file != GRF)) return false;
    p->to = H_CHUNKS;
    p->to_at = (u16)at;
  }
  for (u32 k = 0; k < 2; k++) {
    const struct operand *const o = &i->src[k];
    const struct input *const in = &s->src[k];
    const u32 size = type_size(o->type);
    if (in->all != NULL && k == 1 && same_bits(in->all, 4) && (i->op != OP_MUL || o->type == UW) &&
        (i->op == OP_MUL || type_signed(o->type) == type_signed(i->src[0].type))) {
      p->from[k] = H_CONST;
      continue;
    }
    if (o->file != GRF || in->where != NULL || in->all != NULL) return false;
    if (k == 0 || i->op != OP_MUL ? size != 4 : o->type != UW) return false;
    if (k == 1 && size == 4 && type_signed(o->type) != type_signed(i->src[0].type)) return false;
    if (in->stride != 0 && (in->stride != 4 || (in->at & ~3u) % CHUNK != 0)) return false;
    p->from[k] = in->stride == 0 ? H_ONE : size == 4 ? H_CHUNKS : H_PART;
  }
  p->groups = i->lanes / 8;
  return true;
}
static bool plan_lanes(struct plan *p, u32 grfs) {
  struct step *const s = p->s;
  const struct inst *const i = &s->i;
  const u32 op = i->op, type = i->dst.type;
  p->masked = !i->no_mask;
  if (s->half != NULL) return false;
  if (s->kernel == NULL) return plan_wide(p, grfs);
  if (i->lanes != 1 && i->lanes != 8 && i->lanes != 16 && i->lanes != 32) return false;

  p->conditional = i->cond != C_NONE && op != OP_SEL && op != OP_CSEL;
  p->predicated = i->predicate != P_NONE && op != OP_SEL;
  const bool picks = op == OP_SEL && i->cond == C_NONE;
  if (picks && i->predicate == P_NONE) return false;
  if (p->predicated && (i->predicate != P_NORMAL || i->lanes == 1)) return false;
  if (p->conditional || p->predicated || picks) {
    const u32 shift = (i->flag & 1) * 16 + i->first;
    if (shift + i->lanes > 32 || (i->lanes > 1 && shift % 8 != 0)) return false;
  }
  const u32 sources = op == OP_MATH ? 1 : i->sources;
  u32 floating = 0, widest = type_size(type);
  p->sign = true;
  for (u32 k = 0; k < sources; k++) {
    const struct operand *const o = &i->src[k];
    floating += type_float(o->type);
    if (type_size(o->type) > widest) widest = type_size(o->type);
    if (type_size(o->type) == 4 && o->type == UD) p->sign = false;
  }
  p->sort = floating != 0 ? FLOATING : widest == 8 ? LONG : WHOLE;
  p->even = i->lanes > 1 && !picks;
  p->groups = p->sort == LONG ? (i->lanes + 3) / 4 : (i->lanes + 7) / 8;
  if (p->groups > 4 || (p->groups > 2 && p->predicated && p->conditional)) return false;
  for (u32 k = 0; k < sources; k++)
    if (!plan_source(p, k)) return false;
  if (!plan_result(p)) return false;

  switch (op) {
  case OP_MOV: break;
  case OP_ADD:
  case OP_AND:
  case OP_OR:
  case OP_XOR:
  case OP_NOT: break;
  case OP_MUL:
  case OP_MAD:
  case OP_ADD3:
  case OP_CMP:
  case OP_SEL:
  case OP_CSEL:
  case OP_FRC:
  case OP_RNDU:
  case OP_RNDD:
  case OP_RNDE:
  case OP_RNDZ:
  case OP_ASR:
    if (p->sort == LONG) return false;
    break;
  case OP_SHL:
  case OP_SHR:
    if (p->sort == LONG && type != Q && type != UQ) return false;
    break;
  case OP_BFE:
    if (p->from[0] != H_CONST || p->from[1] != H_CONST || !same_bits(s->src[0].all, 4) || !same_bits(s->src[1].all, 4)) return false;
    break;
  case OP_MATH:
    if (i->function != M_INV && i->function != M_SQRT && i->function != M_RSQ) return false;
    break;
  default: return false;
  }
  if (p->sort == WHOLE && type == HF) return false;
  if (p->sort == LONG && (p->predicated || type_float(type) || type_size(type) < 4 || i->lanes == 8 || i->lanes == 32)) return false;
  if (p->sort == LONG && p->to == H_CHUNKS && type_size(type) == 4 && p->groups % 2 != 0) return false;
  if (i->cond == C_O) return false;
  return true;
}
void jit_plan(struct plan *p, struct step *s, u32 grfs) {
  const struct inst *const i = &s->i;
  *p = (struct plan){.s = s, .what = P_RUN};
  if (i->form == FORM_BRANCH) p->what = P_BRANCH;
  else if (i->form == FORM_SEND) p->what = P_SEND;
  else if (i->form == FORM_NOP) p->what = P_NOTHING;
  else if (i->op == OP_SYNC) p->what = i->function == S_NOP || i->function == S_ALLRD || i->function == S_ALLWR || i->function == S_FENCE ? P_NOTHING : P_SPECIAL;
  else if (s->special) p->what = P_SPECIAL;
  else if (plan_lanes(p, grfs)) p->what = P_LANES;
}

/** Which chunk (or how many bytes from where on) a group of a source is in. */
static u32 source_at(const struct plan *p, u32 k, u32 g, u32 *bytes) {
  const struct input *const in = &p->s->src[k];
  *bytes = CHUNK;
  switch (p->from[k]) {
  case H_CHUNKS:
  case H_NEAR: return in->at + g * CHUNK;
  case H_PART: return (in->at & ~3u) + g * CHUNK;
  case H_WORDS:
  case H_DWORDS: *bytes = 16; return in->at + g * 16;
  case H_BYTES: *bytes = 8; return in->at + g * 8;
  case H_PICK: return (in->where != NULL ? in->where[8 * g] : in->at + 8 * g * in->stride) / CHUNK * CHUNK;
  default: *bytes = type_size(p->s->i.src[k].type); return p->from[k] == H_EACH ? in->where[8 * g] : in->at;
  }
}
static u32 sources_of(const struct plan *p) { return p->s->i.op == OP_MATH || p->sort == WIDE ? p->sort == WIDE ? 2 : 1 : p->s->i.sources; }
/** The flags' byte where an instruction's begin. */
static u32 flag_byte(const struct inst *i) { return (i->flag >> 1) * 4 + ((i->flag & 1) * 16 + i->first) / 8; }
static u32 mask_id(const struct plan *p, u32 g) {
  // (Of 64 bits, a chunk has four lanes.)
  if (p->sort == LONG && (p->to != H_CHUNKS || type_size(p->s->i.dst.type) == 8)) return 4 + p->s->i.first / 4 + g;
  return p->s->i.first / 8 + g;
}
/** How many chunks its result is. */
static u32 chunks_of(const struct plan *p) {
  return p->to == H_WORDS ? (p->groups + 1) / 2 : p->sort == LONG && type_size(p->s->i.dst.type) == 4 ? p->groups / 2 : p->groups;
}
bool jit_calls(const struct plan *p, bool all) { return p->what == P_RUN || (p->what == P_LANES && !all && p->masked && p->s->i.lanes == 1); }

void jit_look_ahead(struct jit *j, struct plan *p, u32 n) {
  const bool all = j->all;
  u16 fate[KEYS];
  for (u32 c = 0; c < KEYS; c++) fate[c] = NOT_HERE;
  // (A mul to the accumulator and a macl of the same are one multiplication.)
  for (u32 k = 1; k < n; k++) {
    struct plan *const a = &p[k - 1], *const b = &p[k];
    if (a->what != P_LANES || b->what != P_LANES || a->sort != WIDE || b->sort != WIDE || a->s->i.op != OP_MUL || b->s->i.op == OP_MUL) continue;
    if (a->s->i.lanes != b->s->i.lanes || a->masked != b->masked || a->s->i.first != b->s->i.first) continue;
    if (a->s->i.src[0].type != b->s->i.src[0].type) continue;
    bool same = true;
    for (u32 m = 0; m < 2; m++) {
      const struct input *const x = &a->s->src[m], *const y = &b->s->src[m];
      if (x->all != NULL || y->all != NULL) same &= x->all != NULL && y->all != NULL && *(const u32 *)x->all == (*(const u32 *)y->all & 0xffff);
      else same &= x->at == y->at && x->stride == y->stride;
    }
    if (!same) continue;
    b->pair = true;
    a->what = P_NOTHING;
  }
  for (u32 k = n; k-- > 0;) {
    struct plan *const q = &p[k];
    if (q->what == P_NOTHING) continue;
    if (q->what != P_LANES || jit_calls(q, all)) {
      // Whatever's called reads memory, and leaves nothing in the host's registers.
      for (u32 c = 0; c < KEYS; c++) fate[c] = (u16)k;
      continue;
    }
    const struct inst *const i = &q->s->i;
    const bool some = q->masked && !all;
    if (q->conditional) {
      const u32 at = KEY_FLAG + flag_byte(i);
      for (u32 g = 0; g < q->groups; g++) {
        q->flags_after[g] = fate[at + g];
        fate[at + g] = GONE_ALL;
      }
    }
    if (q->sort == WIDE) {
      for (u32 g = 0; g < q->groups; g++) {
        const u32 low = (ARF0 + ACC) / CHUNK + g, up = (ARF0 + ACC_HIGH) / CHUNK + g;
        q->acc_after[g] = fate[low];
        q->high_after[g] = fate[up];
        fate[low] = fate[up] = (u16)(some ? GONE_ACTIVE + mask_id(q, g) : GONE_ALL);
      }
    }
    if (q->to == H_CHUNKS || (q->to == H_WORDS && q->to_at % CHUNK == 0 && q->groups % 2 == 0)) {
      const bool whole = !q->predicated && (q->to == H_CHUNKS || !some);
      if (q->sort != WIDE || i->op != OP_MUL)
        for (u32 g = 0; g < chunks_of(q); g++) {
          const u32 c = q->to_at / CHUNK + g;
          q->after[g] = fate[c];
          fate[c] = (u16)(!whole ? k : some ? GONE_ACTIVE + mask_id(q, g) : GONE_ALL);
        }
    } else if (q->to != H_NOWHERE) {
      const u32 bytes = q->to == H_LANE ? type_size(i->dst.type) : i->lanes * q->s->to_stride;
      for (u32 c = q->to_at / CHUNK; c <= (q->to_at + bytes - 1) / CHUNK; c++) fate[c] = (u16)k;
      if (q->to_at >= ARF0 + FLAGS && q->to_at < ARF0 + FLAGS + 16)
        for (u32 c = 0; c < 16; c++) fate[KEY_FLAG + c] = GONE_ALL;
    }
    for (u32 m = sources_of(q); m-- > 0;) {
      if (q->from[m] == H_CONST) continue;
      for (u32 g = q->groups; g-- > 0;) {
        u32 bytes;
        const u32 at = source_at(q, m, g, &bytes);
        q->next[m][g] = fate[at / CHUNK];
        for (u32 c = at / CHUNK; c <= (at + bytes - 1) / CHUNK; c++) fate[c] = (u16)k;
      }
    }
    if (q->sort == WIDE && !q->pair && i->op != OP_MUL)
      for (u32 g = 0; g < q->groups; g++) fate[(ARF0 + ACC) / CHUNK + g] = fate[(ARF0 + ACC_HIGH) / CHUNK + g] = (u16)k;
    if ((i->predicate != P_NONE) && i->lanes > 1)
      for (u32 g = 0; g < q->groups; g++) fate[KEY_FLAG + flag_byte(i) + g] = (u16)k;
  }
  // What's still held from the block before.
  for (u32 r = 2; r < 16; r++)
    if (j->hold[r].key != NOBODY) j->hold[r].next = fate[j->hold[r].key];
}
void jit_nothing_held(struct jit *j) {
  for (u32 r = 0; r < 16; r++) j->hold[r] = (struct hold){.key = NOBODY};
  memset(j->where, -1, sizeof j->where);
}

// ---------------------------------------------------- the host's registers

static void forget(struct jit *j, u32 r) {
  if (j->hold[r].key != NOBODY) j->where[j->hold[r].key] = -1;
  j->hold[r] = (struct hold){.key = NOBODY};
}
/** Into r, whether each lane of a mask runs. */
static void make_mask(struct jit *j, u32 r, u32 id) {
  u32 bits[8];
  for (u32 n = 0; n < 8; n++) bits[n] = id < 4 ? BIT(8 * id + n) : BIT(4 * (id - 4) + n / 2);
  const struct rm all = constant(j, bits);
  x2(j, V_LOAD1, r, host(ACTIVE));
  v2(j, V_ONE_D, r, host(r));
  v3(j, VP_AND, r, r, all);
  v3(j, VP_SAME, r, r, all);
}
/** What memory has for the lanes that don't run is put to it. Uses ymm0 and ymm1. */
static void complete(struct jit *j, u32 r) {
  struct hold *const h = &j->hold[r];
  if (!h->partial) return;
  int m = j->where[KEY_MASK + h->mask];
  if (m < 0) {
    // (The next one most likely wants it, too: it's kept if there's room.)
    m = 1;
    for (u32 n = 2; n < 16 && m == 1; n++)
      if (j->hold[n].key == NOBODY && !(j->busy >> n & 1)) m = (int)n;
    make_mask(j, (u32)m, h->mask);
    if (m != 1) {
      j->hold[m] = (struct hold){.key = (u16)(KEY_MASK + h->mask), .next = (u16)(j->now + 2)};
      j->where[KEY_MASK + h->mask] = (int8_t)m;
    }
  }
  v2(j, V_LOADU, 0, thread_at(h->key * CHUNK));
  blend(j, r, host(r), 0, (u32)m);
  h->partial = false;
}
static void store_out(struct jit *j, u32 r) {
  struct hold *const h = &j->hold[r];
  if (!h->dirty) return;
  complete(j, r);
  v2(j, V_STOREU, r, thread_at(h->key * CHUNK));
  h->dirty = false;
}
static bool gone(const struct hold *h) { return h->next == GONE_ALL || (h->partial && h->next == GONE_ACTIVE + h->mask); }
/** One that's free for the instruction at hand: what's needed last goes. */
static u32 take(struct jit *j) {
  u32 best = 0;
  for (u32 r = 2; r < 16; r++) {
    if (j->busy >> r & 1) continue;
    if (j->hold[r].key == NOBODY) {
      best = r;
      break;
    }
    if (best == 0 || j->hold[r].next > j->hold[best].next) best = r;
  }
  if (best == 0) bug("an instruction needs more registers than there are");
  if (j->hold[best].key != NOBODY) {
    if (!gone(&j->hold[best])) store_out(j, best);
    forget(j, best);
  }
  j->busy |= BIT(best);
  return best;
}
/** r is that chunk from now on. */
static void keep(struct jit *j, u32 r, u32 key, u32 next) {
  if (j->where[key] >= 0) forget(j, (u32)j->where[key]);
  j->hold[r] = (struct hold){.key = (u16)key, .next = (u16)next};
  j->where[key] = (int8_t)r;
}
static u32 mask_of(struct jit *j, u32 id) {
  if (j->where[KEY_MASK + id] < 0) {
    const u32 r = take(j);
    make_mask(j, r, id);
    keep(j, r, KEY_MASK + id, 0);
  }
  const u32 r = (u32)j->where[KEY_MASK + id];
  // (Most likely the next one wants it, too.)
  j->hold[r].next = (u16)(j->now + 2);
  j->busy |= BIT(r);
  return r;
}
/**
 * Whether a flag is set for eight lanes, from a byte of the flags on: for those that run by a mask, or all (NOBODY). (Flags are written and read by 16 bits at
 * most, but for 32 lanes: more than was written at once takes the CPU long to read again.)
 */
static u32 flags_of(struct jit *j, u32 byte, u32 id) {
  const int there = j->where[KEY_FLAG + byte];
  u32 r;
  if (there >= 0 && (!j->hold[there].partial || j->hold[there].mask == id)) r = (u32)there;
  else {
    r = take(j);
    u32 bits[8];
    for (u32 n = 0; n < 8; n++) bits[n] = BIT(byte % 2 * 8 + n);
    const struct rm all = constant(j, bits);
    v2(j, V_ONE_W, r, thread_at(ARF0 + FLAGS + byte / 2 * 2));
    v3(j, VP_AND, r, r, all);
    v3(j, VP_SAME, r, r, all);
    keep(j, r, KEY_FLAG + byte, j->now);
  }
  j->busy |= BIT(r);
  return r;
}
/** Memory has the newest of these bytes; and is about to be written there, if that's said. */
static void settle(struct jit *j, u32 at, u32 bytes, bool write) {
  for (u32 c = at / CHUNK; c <= (at + bytes - 1) / CHUNK; c++) {
    const int r = j->where[c];
    if (r < 0) continue;
    store_out(j, (u32)r);
    if (write) forget(j, (u32)r);
  }
  if (write && at + bytes > ARF0 + FLAGS && at < ARF0 + FLAGS + 16)
    for (u32 b = 0; b < 16; b++)
      if (j->where[KEY_FLAG + b] >= 0) forget(j, (u32)j->where[KEY_FLAG + b]);
}
void jit_flush(struct jit *j, bool stay) {
  j->busy = 0;
  // (What needn't be written makes room for masks, which the others are written by.)
  for (u32 r = 2; r < 16; r++) {
    const struct hold *const h = &j->hold[r];
    if (h->key != NOBODY && (gone(h) || (!stay && !h->dirty && (h->key < KEY_MASK || h->key >= KEY_FLAG)))) forget(j, r);
  }
  for (u32 r = 2; r < 16; r++) {
    if (!j->hold[r].dirty) continue;
    store_out(j, r);
    if (!stay) forget(j, r);
  }
  for (u32 r = 2; r < 16 && !stay; r++) forget(j, r);
}
/** A chunk for whoever runs by a mask (NOBODY: for all lanes), where it is; in a register, if it's wanted again. */
static struct rm chunk(struct jit *j, u32 c, u32 id, bool again) {
  int r = j->where[c];
  if (r < 0) {
    if (!again) return thread_at(c * CHUNK);
    r = (int)take(j);
    v2(j, V_LOADU, (u32)r, thread_at(c * CHUNK));
    keep(j, (u32)r, c, j->now);
  } else if (j->hold[r].partial && j->hold[r].mask != id) complete(j, (u32)r);
  j->hold[r].next = (u16)j->now;
  j->busy |= BIT(r);
  return host((u32)r);
}
static u32 in_register(struct jit *j, struct rm m) {
  if (m.is == IN_REG) return m.n;
  const u32 r = take(j);
  v2(j, V_LOADU, r, m);
  return r;
}
/** In a register that can be written to. */
static u32 own(struct jit *j, struct rm m) {
  if (m.is == IN_REG && j->hold[m.n].key == NOBODY) return m.n;
  const u32 r = take(j);
  v2(j, m.is == IN_REG ? V_LOAD : V_LOADU, r, m);
  return r;
}

// ------------------------------------------------------------------ sources

/** 16 bytes of a chunk, for something that makes 32 of them. */
static struct rm half_chunk(struct jit *j, u32 at, u32 id, bool again) {
  // (Which lanes run is of other chunks than this one: it has to be all of it.)
  const struct rm m = chunk(j, at / CHUNK, id, again);
  if (m.is != IN_REG) return thread_at(at);
  if (at % CHUNK == 0) return m;
  const u32 r = take(j);
  v2i(j, VP_UPPER, m.n, host(r), 1);
  return host(r);
}
/** The numbers of a group, without its minus and so on. */
static struct rm numbers(struct jit *j, const struct plan *p, u32 k, u32 g, u32 id) {
  const struct input *const in = &p->s->src[k];
  const struct operand *const o = &p->s->i.src[k];
  const u32 size = type_size(o->type);
  const bool sign = type_signed(o->type), again = p->next[k][g] < NOT_HERE;
  u32 bytes;
  const u32 at = source_at(p, k, g, &bytes);
  if (p->from[k] == H_CONST) return constant(j, (const u8 *)in->all + g * CHUNK);
  if (p->from[k] == H_CHUNKS) return chunk(j, at / CHUNK, id, again);
  if (p->from[k] == H_NEAR) {
    settle(j, at, bytes, false);
    return thread_at(at);
  }
  const u32 r = take(j);
  switch (p->from[k]) {
  case H_ONE:
  case H_EACH:
  case H_LANE: {
    const bool one = p->from[k] != H_LANE;
    settle(j, at, size, false);
    if (p->sort == LONG) {
      if (size == 8) one ? v2(j, V_ONE_Q, r, thread_at(at)) : x2(j, VEX(2, 1, 0, 0x7e), r, thread_at(at));
      else {
        x2(j, V_LOAD1, r, thread_at(at));
        x2(j, sign ? VP_LONG_SIGN : VP_LONG, r, host(r));
        if (one) v2(j, V_ONE_Q, r, host(r));
      }
    } else if (size == 4) one ? v2(j, V_ONE, r, thread_at(at)) : x2(j, V_LOAD1, r, thread_at(at));
    else if (o->type == HF && one) {
      x2(j, V_ONE_W, r, thread_at(at));
      v2(j, V_FROM_HALF, r, host(r));
    } else {
      gr(j, size == 2 ? sign ? MOVSX16 : MOVZX16 : sign ? MOVSX8 : MOVZX8, RAX, thread_at(at));
      x2(j, V_LOAD1, r, host(RAX));
      if (o->type == HF) x2(j, V_FROM_HALF, r, host(r));
      else if (one) v2(j, V_ONE_D, r, host(r));
    }
    break;
  }
  case H_WORDS: v2(j, o->type == HF ? V_FROM_HALF : sign ? VP_WORDS_SIGN : VP_WORDS, r, half_chunk(j, at, NOBODY, again)); break;
  case H_DWORDS: v2(j, sign ? VP_LONG_SIGN : VP_LONG, r, half_chunk(j, at, NOBODY, again)); break;
  case H_BYTES:
    settle(j, at, bytes, false);
    v2(j, sign ? VP_BYTES_SIGN : VP_BYTES, r, thread_at(at));
    break;
  case H_PART: {
    const u32 off = in->at % 4 * 8, bits = size * 8;
    const u32 from = in_register(j, chunk(j, at / CHUNK, id, again));
    if (sign && off + bits < 32) {
      by(j, BY_LEFT, r, from, 32 - off - bits);
      by(j, BY_RIGHT_SIGN, r, r, 32 - bits);
    } else if (sign) by(j, BY_RIGHT_SIGN, r, from, 32 - bits);
    else {
      if (off != 0) by(j, BY_RIGHT, r, from, off);
      if (off + bits < 32) v3(j, VP_AND, r, off != 0 ? r : from, constant32(j, BIT(bits) - 1));
    }
    break;
  }
  case H_PICK: {
    u32 which[8];
    for (u32 n = 0; n < 8; n++) which[n] = (in->where != NULL ? in->where[8 * g + n] : in->at + (8 * g + n) * in->stride) % CHUNK / 4;
    v2(j, V_LOADU, r, constant(j, which));
    v3(j, VP_PICK, r, r, chunk(j, at / CHUNK, NOBODY, again));
    break;
  }
  default: bug("a source of no kind");
  }
  return host(r);
}
static struct rm changed_source(struct jit *j, const struct plan *p, u32 k, u32 g, u32 id) {
  const struct inst *const i = &p->s->i;
  const struct operand *const o = &i->src[k];
  struct rm m = numbers(j, p, k, g, id);
  if (p->from[k] == H_CONST) return m;
  const bool sign = type_signed(o->type);
  if (p->sort == FLOATING) {
    if (o->type == HF && !CR_HALVES(j) && i->op != OP_MOV && i->op != OP_SEL && i->op != OP_CSEL) {
      // Those too small to be normal are nothing.
      const u32 t = take(j), r = own(j, m), least = in_register(j, constant32(j, 0x38800000));
      v3(j, V_AND, t, r, constant32(j, 0x7fffffff));
      v3(j, VP_MORE, t, least, host(t));
      v3(j, V_AND, t, t, constant32(j, 0x7fffffff));
      v3(j, V_ANDN, r, t, host(r));
      m = host(r);
    }
    if (!o->negate && !o->abs) return m;
    const u32 from = in_register(j, m), r = j->hold[from].key == NOBODY ? from : take(j);
    v3(j, !o->abs ? V_XOR : o->negate ? V_OR : V_AND, r, from, constant32(j, o->abs && !o->negate ? 0x7fffffff : 0x80000000));
    return host(r);
  }
  const bool abs = o->abs && sign;
  if (logic(i->op) ? !o->negate : !o->negate && !abs) return m;
  const u32 r = take(j);
  if (logic(i->op)) {
    v3(j, VP_XOR, r, in_register(j, m), constant32(j, ONES));
    return host(r);
  }
  if (abs) {
    v2(j, VP_ABS, r, m);
    m = host(r);
  }
  if (o->negate) {
    const u32 zero = take(j);
    v3(j, VP_XOR, zero, zero, host(zero));
    v3(j, p->sort == LONG ? VP_SUB64 : VP_SUB, r, zero, m);
  }
  return host(r);
}
/** A source as it's reckoned with: in one register at most. */
static struct rm source(struct jit *j, const struct plan *p, u32 k, u32 g, u32 id) {
  const u32 before = j->busy;
  const struct rm m = changed_source(j, p, k, g, id);
  j->busy = m.is == IN_REG ? before | BIT(m.n) : before;
  return m;
}

// ------------------------------------------------------------------ kernels

/** Whether it holds for each lane: ones or none. */
static u32 compared(struct jit *j, u32 cond, struct rm a, struct rm b, bool floats, bool sign) {
  const u32 r = take(j);
  if (floats) {
    // (Of what's no number only "not equal" holds.)
    static const u8 HOLDS[] = {[C_Z] = 0x00, [C_NZ] = 0x04, [C_G] = 0x1e, [C_GE] = 0x1d, [C_L] = 0x11, [C_LE] = 0x12, [C_U] = 0x03};
    v3i(j, V_COMPARE, r, in_register(j, a), b, HOLDS[cond]);
    return r;
  }
  bool turn = false;
  switch (cond) {
  case C_NZ: turn = true; // fallthrough
  case C_Z: v3(j, VP_SAME, r, in_register(j, a), b); break;
  case C_LE: turn = true; // fallthrough
  case C_G:
    if (sign) v3(j, VP_MORE, r, in_register(j, a), b);
    else {
      const u32 x = in_register(j, a);
      v3(j, VP_MINU, r, x, b);
      v3(j, VP_SAME, r, r, host(x));
      turn = !turn;
    }
    break;
  case C_GE: turn = true; // fallthrough
  case C_L:
    if (sign) v3(j, VP_MORE, r, in_register(j, b), a);
    else {
      const u32 x = in_register(j, a);
      v3(j, VP_MAXU, r, x, b);
      v3(j, VP_SAME, r, r, host(x));
      turn = !turn;
    }
    break;
  default: v3(j, VP_XOR, r, r, host(r)); break;
  }
  if (turn) v3(j, VP_XOR, r, r, constant32(j, ONES));
  return r;
}
/** Floats as integers: towards zero, the nearest there is, and 0 for what's no number. */
static u32 whole_of(struct jit *j, u32 type, struct rm a) {
  const u32 r = take(j);
  if (type == D) {
    const u32 x = in_register(j, a), t = take(j);
    v2(j, V_TO_D, r, host(x));
    v3i(j, V_COMPARE, t, x, constant32(j, 0x4f000000), 0x1d);
    v3(j, V_XOR, r, r, host(t));
    v3i(j, V_COMPARE, t, x, host(x), 0x07);
    v3(j, V_AND, r, r, host(t));
    return r;
  }
  const u32 zero = take(j);
  v3(j, V_XOR, zero, zero, host(zero));
  if (type == UD) {
    const u32 x = take(j), t = take(j), u = take(j);
    v3(j, V_MAX, x, in_register(j, a), host(zero));
    v2(j, V_TO_D, r, host(x));
    // From 2^31 on: less that, and its bit put to it again.
    v3(j, V_SUB, t, x, constant32(j, 0x4f000000));
    v2(j, V_TO_D, t, host(t));
    by(j, BY_RIGHT_SIGN, u, r, 31);
    v3(j, V_AND, t, t, host(u));
    v3(j, V_OR, r, r, host(t));
    v3i(j, V_COMPARE, t, x, constant32(j, 0x4f800000), 0x1d);
    v3(j, V_OR, r, r, host(t));
    return r;
  }
  const bool sign = type_signed(type);
  const float top = type == UW ? 65535 : type == W ? 32767 : type == UB ? 255 : 127, low = type == W ? -32768 : -128;
  u32 bits;
  if (sign) {
    const u32 x = in_register(j, a);
    v3i(j, V_COMPARE, zero, x, host(x), 0x07);
    v3(j, V_AND, r, zero, host(x));
    memcpy(&bits, &low, 4);
    v3(j, V_MAX, r, r, constant32(j, bits));
  } else v3(j, V_MAX, r, in_register(j, a), host(zero));
  memcpy(&bits, &top, 4);
  v3(j, V_MIN, r, r, constant32(j, bits));
  v2(j, V_TO_D, r, host(r));
  return r;
}
/** The one or the other: least or most, and the number if the other's none. */
static u32 extreme(struct jit *j, const struct plan *p, struct rm a, struct rm b) {
  const bool least = p->s->i.cond == C_L;
  const u32 r = take(j), x = in_register(j, a);
  bool known = false, zero = false;
  if (p->from[1] == H_CONST) {
    known = true;
    for (u32 n = 0; n < 32; n++) {
      const u32 v = ((const u32 *)p->s->src[1].all)[n] & 0x7fffffff;
      known &= v <= 0x7f800000;
      zero |= v < 0x800000;
    }
  }
  // (These make 0 of very small ones, if those are nothing to the CPU just now.)
  if (known && (j->cr0 & CR_KEEP_F) && (least || !zero)) {
    v3(j, least ? V_MIN : V_MAX, r, x, b);
    return r;
  }
  const u32 y = in_register(j, b);
  v3i(j, V_COMPARE, r, x, host(y), least ? 0x11 : 0x1d);
  if (!known) {
    const u32 t = take(j);
    v3i(j, V_COMPARE, t, y, host(y), 0x03);
    v3(j, V_OR, r, r, host(t));
  }
  blend(j, r, host(x), y, r);
  return r;
}
/** What's shifted by the same for all lanes, or by a number each. */
static void shifted(struct jit *j, const struct plan *p, u32 r, u32 g, u32 id, u32 which, u32 op) {
  const u32 a = in_register(j, source(j, p, 0, g, id)), most = p->sort == LONG ? 63 : 31;
  if (p->from[1] == H_CONST && same_bits(p->s->src[1].all, p->sort == LONG ? 8 : 4)) {
    const u32 n = *(const u32 *)p->s->src[1].all & most;
    if (p->sort == LONG) by64(j, which, r, a, n);
    else by(j, which, r, a, n);
    return;
  }
  const struct rm b = source(j, p, 1, g, id);
  const u32 n = take(j);
  u64 mask[4];
  for (u32 k = 0; k < 4; k++) mask[k] = p->sort == LONG ? 63 : 31 | 31ull << 32;
  v2(j, V_LOADU, n, constant(j, mask));
  v3(j, VP_AND, n, n, b);
  v3(j, op, r, a, host(n));
}
static void two(struct jit *j, u32 op, u32 r, struct rm a, struct rm b) {
  // (Of integers it doesn't matter which is which.)
  if (a.is != IN_REG && b.is == IN_REG) v3(j, op, r, b.n, a);
  else v3(j, op, r, in_register(j, a), b);
}
/** The result for a group of lanes, in a register of its own. */
static u32 reckon(struct jit *j, const struct plan *p, u32 g, u32 id) {
  const struct inst *const i = &p->s->i;
  const u32 op = i->op, type = i->dst.type;
  if (op == OP_SHL || op == OP_SHR || op == OP_ASR) {
    const u32 r = take(j);
    const bool sign = op == OP_ASR && (type_signed(i->src[0].type) || type_size(i->src[0].type) < 4);
    if (op == OP_SHL) shifted(j, p, r, g, id, BY_LEFT, p->sort == LONG ? VP_LEFT64 : VP_LEFT);
    else shifted(j, p, r, g, id, sign ? BY_RIGHT_SIGN : BY_RIGHT, p->sort == LONG ? VP_RIGHT64 : sign ? VP_RIGHT_SIGN : VP_RIGHT);
    return r;
  }
  if (op == OP_BFE) {
    const u32 many = *(const u32 *)p->s->src[0].all & 31, at = *(const u32 *)p->s->src[1].all & 31;
    const u32 r = take(j), c = in_register(j, source(j, p, 2, g, id));
    const u32 drop = many + at < 32 ? 32 - many - at : 0, n = many + at < 32 ? 32 - many : at;
    if (many == 0) v3(j, VP_XOR, r, r, host(r));
    else {
      by(j, BY_LEFT, r, c, drop);
      by(j, type_signed(i->src[2].type) ? BY_RIGHT_SIGN : BY_RIGHT, r, r, n);
    }
    return r;
  }
  const struct rm a = source(j, p, 0, g, id);
  if (op == OP_MOV) {
    if (p->sort == FLOATING && !type_float(type)) return whole_of(j, type, a);
    if (p->sort != WHOLE || !type_float(type)) return own(j, a);
    const u32 r = take(j);
    if (i->src[0].type != UD) {
      v2(j, V_TO_F, r, a);
      return r;
    }
    // Two halves, whose sum is rounded once.
    const u32 x = in_register(j, a), t = take(j);
    by(j, BY_RIGHT, t, x, 16);
    v2(j, V_TO_F, t, host(t));
    v3(j, VP_AND, r, x, constant32(j, 0xffff));
    v2(j, V_TO_F, r, host(r));
    v3(j, V_FMA231, r, t, constant32(j, 0x47800000));
    return r;
  }
  if (op == OP_NOT) {
    const u32 r = take(j);
    v3(j, VP_XOR, r, in_register(j, a), constant32(j, ONES));
    return r;
  }
  if (op == OP_MATH && i->function == M_INV) {
    const u32 r = take(j);
    v2(j, V_LOADU, r, constant32(j, 0x3f800000));
    v3(j, V_DIV, r, r, a);
    return r;
  }
  if (op == OP_MATH && i->function == M_RSQ) {
    // By doubles, as eu_math16() has it: four lanes and four.
    const double one = 1;
    u64 ones[4];
    for (u32 k = 0; k < 4; k++) memcpy(&ones[k], &one, 8);
    const struct rm all = constant(j, ones);
    const u32 x = in_register(j, a), r = take(j), low = take(j), up = take(j);
    v2(j, VD_FROM_F, low, host(x));
    v2i(j, VP_UPPER, x, host(up), 1);
    v2(j, VD_FROM_F, up, host(up));
    v2(j, VD_SQRT, low, host(low));
    v2(j, VD_SQRT, up, host(up));
    v2(j, V_LOADU, r, all);
    v3(j, VD_DIV, low, r, host(low));
    v3(j, VD_DIV, up, r, host(up));
    v2(j, VD_TO_F, low, host(low));
    v2(j, VD_TO_F, up, host(up));
    v3i(j, VP_JOIN, r, low, host(up), 1);
    return r;
  }
  if (op == OP_MATH || op == OP_RNDU || op == OP_RNDD || op == OP_RNDE || op == OP_RNDZ || op == OP_FRC) {
    const u32 r = take(j);
    if (op == OP_MATH) {
      v2(j, V_SQRT, r, a);
      return r;
    }
    const struct rm x = op == OP_FRC ? host(in_register(j, a)) : a;
    v2i(j, V_ROUND, r, x, 8 | (op == OP_RNDU ? 2 : op == OP_RNDE ? 0 : op == OP_RNDZ ? 3 : 1));
    if (op == OP_FRC) v3(j, V_SUB, r, x.n, host(r));
    return r;
  }
  const struct rm b = source(j, p, 1, g, id);
  switch (op) {
  case OP_ADD: {
    const u32 r = take(j);
    if (p->sort == FLOATING) v3(j, V_ADD, r, in_register(j, a), b);
    else two(j, p->sort == LONG ? VP_ADD64 : VP_ADD, r, a, b);
    return r;
  }
  case OP_MUL: {
    const u32 r = take(j);
    if (p->sort == FLOATING) v3(j, V_MUL, r, in_register(j, a), b);
    else two(j, VP_MUL, r, a, b);
    return r;
  }
  case OP_AND:
  case OP_OR:
  case OP_XOR: {
    const u32 r = take(j);
    two(j, op == OP_AND ? VP_AND : op == OP_OR ? VP_OR : VP_XOR, r, a, b);
    return r;
  }
  case OP_CMP: return compared(j, i->cond, a, b, p->sort == FLOATING, p->sign);
  case OP_SEL: {
    if (i->cond == C_NONE) break;
    if (p->sort == FLOATING) return extreme(j, p, a, b);
    const u32 r = take(j);
    two(j, i->cond == C_L ? p->sign ? VP_MIN : VP_MINU : p->sign ? VP_MAX : VP_MAXU, r, a, b);
    return r;
  }
  case OP_MAD: {
    const struct rm c = source(j, p, 2, g, id);
    if (p->sort == FLOATING) {
      const u32 y = in_register(j, b), r = own(j, a);
      v3(j, V_FMA231, r, y, c);
      return r;
    }
    const u32 r = take(j);
    two(j, VP_MUL, r, b, c);
    v3(j, VP_ADD, r, r, a);
    return r;
  }
  case OP_ADD3: {
    const u32 r = take(j);
    two(j, VP_ADD, r, a, b);
    v3(j, VP_ADD, r, r, source(j, p, 2, g, id));
    return r;
  }
  case OP_CSEL: {
    const struct rm c = source(j, p, 2, g, id);
    const u32 zero = take(j);
    v3(j, VP_XOR, zero, zero, host(zero));
    const u32 m = compared(j, i->cond, c, host(zero), p->sort == FLOATING, type_size(i->src[2].type) < 4 || type_signed(i->src[2].type));
    blend(j, m, a, in_register(j, b), m);
    return m;
  }
  }
  // sel, by a flag.
  const u32 r = take(j), shift = (i->flag & 1) * 16 + i->first;
  u32 m;
  if (i->lanes == 1) {
    u32 bits[8] = {BIT(shift % 16)};
    const struct rm bit = constant(j, bits);
    m = take(j);
    gr(j, MOVZX16, RAX, thread_at(ARF0 + FLAGS + (i->flag >> 1) * 4 + shift / 16 * 2));
    x2(j, V_LOAD1, m, host(RAX));
    v3(j, VP_AND, m, m, bit);
    v3(j, VP_SAME, m, m, bit);
  } else m = flags_of(j, flag_byte(i) + g, p->masked && !j->all ? i->first / 8 + g : NOBODY);
  if (i->inverse) blend(j, r, b, in_register(j, a), m);
  else blend(j, r, a, in_register(j, b), m);
  return r;
}

// ------------------------------------------------------------------ results

void jit_mask(struct jit *j, const struct inst *i, bool predicated) {
  const u32 all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  if (i->no_mask || j->all) set(j, RAX, all);
  else {
    gr(j, MOV, RAX, host(ACTIVE));
    shift(j, S_RIGHT, RAX, i->first);
    if (i->first + i->lanes < 32) gi(j, I_AND, host(RAX), all);
  }
  if (!predicated || i->predicate == P_NONE) return;
  const u32 by_bits = (i->flag & 1) * 16 + i->first;
  if (by_bits >= 32) gr(j, XOR, RCX, host(RCX));
  else {
    const u32 at = ARF0 + FLAGS + (i->flag >> 1) * 4, bit = by_bits % 16;
    if (bit + i->lanes > 16) gr(j, MOV, RCX, thread_at(at));
    else gr(j, MOVZX16, RCX, thread_at(at + by_bits / 16 * 2));
    shift(j, S_RIGHT, RCX, bit + i->lanes > 16 ? by_bits : bit);
  }
  if (i->predicate != P_NORMAL) {
    // All lanes, or none.
    gi(j, I_AND, host(RCX), all);
    if (i->predicate == P_ALL) gi(j, I_XOR, host(RCX), all);
    // neg ecx; sbb ecx, ecx: ones, unless it was 0
    gr(j, 0xf7, 3, host(RCX));
    gr(j, 0x19, RCX, host(RCX));
    if ((i->predicate == P_ALL) != i->inverse) gr(j, 0xf7, 2, host(RCX));
  } else if (i->inverse) gr(j, 0xf7, 2, host(RCX));
  gr(j, AND, RAX, host(RCX));
}
/** Whether a predicate holds for a group: as it was before the instruction writes any flags. */
static u32 holds_for(struct jit *j, const struct plan *p, const u32 *flag, u32 g) {
  return p->conditional ? flag[g] : flags_of(j, flag_byte(&p->s->i) + g, p->masked && !j->all ? p->s->i.first / 8 + g : NOBODY);
}
/** Those of a group that are written: all ones or none each; -1: all of them. */
static int who(struct jit *j, const struct plan *p, const u32 *flag, u32 g, u32 id) {
  const bool some = p->masked && !j->all;
  if (!p->predicated) return some ? (int)mask_of(j, id) : -1;
  const u32 f = holds_for(j, p, flag, g);
  if (!some && !p->s->i.inverse) return (int)f;
  const u32 r = take(j), before = j->busy;
  if (some) v3(j, p->s->i.inverse ? VP_ANDN : VP_AND, r, f, host(mask_of(j, id)));
  else v3(j, VP_XOR, r, f, constant32(j, ONES));
  j->busy = before & ~(j->hold[f].key == NOBODY ? 0 : BIT(f));
  return (int)r;
}
/** v is what goes to a chunk. v is that chunk then. */
static void give(struct jit *j, const struct plan *p, u32 c, u32 v, const u32 *flag, u32 g, u32 id, u32 next) {
  const bool some = p->masked && !j->all;
  int old = j->where[c];
  if (old >= 0) j->busy |= BIT(old);
  bool partial = false;
  if (p->predicated) {
    // The rest stays as it is.
    bool whole = !some;
    if (old >= 0 && j->hold[old].partial && (whole || j->hold[old].mask != id)) complete(j, (u32)old);
    // (What's new in lanes that don't run is only here.)
    const bool careful = some && old >= 0 && j->hold[old].dirty && !j->hold[old].partial;
    partial = some && !careful;
    u32 base;
    if (old >= 0) base = (u32)old;
    else {
      base = take(j);
      v2(j, V_LOADU, base, thread_at(c * CHUNK));
    }
    if (careful) blend(j, v, host(v), base, (u32)who(j, p, flag, g, id));
    else if (!p->s->i.inverse) blend(j, v, host(v), base, holds_for(j, p, flag, g));
    else blend(j, v, host(base), v, holds_for(j, p, flag, g));
  } else if (some) {
    if (old >= 0 && j->hold[old].partial && j->hold[old].mask != id) complete(j, (u32)old);
    if (old >= 0 && j->hold[old].dirty && !j->hold[old].partial) blend(j, v, host(v), (u32)old, mask_of(j, id));
    else partial = true;
  }
  keep(j, v, c, next);
  j->hold[v].dirty = true;
  j->hold[v].partial = partial;
  j->hold[v].mask = (u8)id;
}
/** Of floats their halves, in the lower 16 bytes. */
static void halve(struct jit *j, const struct plan *p, u32 r) {
  // (Rounded as the CPU does with floats just now.)
  v2i(j, V_TO_HALF, r, host(r), 4);
  if (p->s->i.op == OP_MOV || CR_HALVES(j)) return;
  const u32 before = j->busy, t = take(j), zero = take(j);
  j->busy = before;
  v3(j, VP_XOR, zero, zero, host(zero));
  v3(j, VP_AND, t, r, constant32(j, 0x7c007c00));
  v3(j, VP_SAME16, t, t, host(zero));
  v3(j, VP_AND, t, t, constant32(j, 0x7fff7fff));
  v3(j, VP_ANDN, r, t, host(r));
}
/** Two of eight numbers, as sixteen of 16 bits each: ones or none (masks), or what's in the lower half of them. */
static void pack(struct jit *j, u32 r, u32 a, u32 b, bool masks) {
  if (masks) v3(j, VP_PACK_SIGN, r, a, host(b));
  else {
    const u32 before = j->busy, t = take(j);
    j->busy = before;
    v3(j, VP_AND, t, a, constant32(j, 0xffff));
    v3(j, VP_AND, r, b, constant32(j, 0xffff));
    v3(j, VP_PACK, r, t, host(r));
  }
  v2i(j, VP_PICK64, r, host(r), 0xd8);
}
/** A result that may be changed: if there's one for all, it's another each time. */
static u32 copy_of(struct jit *j, const struct plan *p, u32 r) {
  if (!p->even) return r;
  const u32 other = take(j);
  v2(j, V_LOAD, other, host(r));
  return other;
}
static void write_words(struct jit *j, const struct plan *p, u32 *result, const u32 *flag) {
  const struct inst *const i = &p->s->i;
  const bool halves = i->dst.type == HF && i->op != OP_CMP, masks = i->op == OP_CMP, chunks = p->to_at % CHUNK == 0 && p->groups % 2 == 0;
  const u32 before = j->busy;
  for (u32 g = 0; g < p->groups; g += chunks ? 2 : 1) {
    j->busy = before;
    const u32 at = p->to_at + 16 * g, id = i->first / 8 + g;
    const u32 r = take(j), low = copy_of(j, p, result[g]), up = chunks ? copy_of(j, p, result[g + 1]) : low;
    if (halves) {
      halve(j, p, low);
      if (chunks) {
        halve(j, p, up);
        v3i(j, VP_JOIN, r, low, host(up), 1);
      } else v2(j, V_LOAD, r, host(low));
    } else pack(j, r, low, up, masks);
    j->busy = before | BIT(r);
    const int m = who(j, p, flag, g, id);
    if (chunks) {
      if (m >= 0) {
        const int n = who(j, p, flag, g + 1, id + 1);
        const u32 both = take(j);
        pack(j, both, (u32)m, (u32)n, true);
        const struct rm old = chunk(j, at / CHUNK, NOBODY, true);
        v3i(j, V_BLEND8, r, old.n, host(r), both << 4);
      }
      keep(j, r, at / CHUNK, p->after[g / 2]);
      j->hold[r].dirty = true;
      continue;
    }
    settle(j, at, 16, true);
    if (m >= 0) {
      const u32 one = take(j), old = take(j);
      pack(j, one, (u32)m, (u32)m, true);
      x2(j, V_LOADU, old, thread_at(at));
      v3i(j, V_BLEND8, r, old, host(r), one << 4);
    }
    x2(j, V_STOREU, r, thread_at(at));
  }
}
static void write_results(struct jit *j, const struct plan *p, u32 *result, const u32 *flag) {
  const struct inst *const i = &p->s->i;
  const u32 size = type_size(i->dst.type);
  switch (p->to) {
  case H_NOWHERE: return;
  case H_LANE:
    settle(j, p->to_at, size, true);
    if (i->dst.type == HF && i->op != OP_CMP) halve(j, p, result[0]);
    if (size == 8) x2(j, VEX(1, 1, 0, 0xd6), result[0], thread_at(p->to_at));
    else if (size == 4) x2(j, V_STORE1, result[0], thread_at(p->to_at));
    else {
      x2(j, V_STORE1, result[0], host(RAX));
      if (size == 2) g16(j, MOV_TO, RAX, thread_at(p->to_at));
      else gr(j, MOV8_TO, RAX, thread_at(p->to_at));
    }
    return;
  case H_WORDS: write_words(j, p, result, flag); return;
  case H_NEAR:
    for (u32 g = 0; g < p->groups; g++) {
      const u32 at = p->to_at + g * CHUNK, id = i->first / 8 + g, before = j->busy;
      const int m = who(j, p, flag, g, id);
      settle(j, at, CHUNK, true);
      u32 v = result[g];
      if (m >= 0) {
        const u32 old = take(j);
        v2(j, V_LOADU, old, thread_at(at));
        blend(j, old, host(v), old, (u32)m);
        v = old;
      }
      v2(j, V_STOREU, v, thread_at(at));
      j->busy = before;
    }
    return;
  case H_PART:
    // The other half of each 32 bits stays: so that's a whole chunk again.
    for (u32 g = 0; g < p->groups; g++) {
      const u32 c = p->to_at / CHUNK + g, id = i->first / 8 + g, before = j->busy;
      const u32 v = copy_of(j, p, result[g]);
      if (i->dst.type == HF && i->op != OP_CMP) {
        halve(j, p, v);
        v2(j, VP_WORDS, v, host(v));
      }
      if (p->to_at % 4 != 0) by(j, BY_LEFT, v, v, 16);
      const u32 old = in_register(j, chunk(j, c, p->masked ? id : NOBODY, true));
      v3i(j, V_BLEND_W, v, old, host(v), p->to_at % 4 != 0 ? 0xaa : 0x55);
      give(j, p, c, v, flag, g, id, NOT_HERE);
      j->busy = before;
    }
    return;
  default: break;
  }
  const bool narrow = p->sort == LONG && size == 4;
  for (u32 g = 0; g < chunks_of(p); g++) {
    const u32 before = j->busy;
    u32 v = narrow ? result[2 * g] : result[g];
    if (narrow) {
      const u32 r = take(j);
      v3i(j, V_SHUFFLE2, r, v, host(result[2 * g + 1]), 0x88);
      v2i(j, VP_PICK64, r, host(r), 0xd8);
      v = r;
    } else if (g + 1 < p->groups) v = copy_of(j, p, v);
    give(j, p, p->to_at / CHUNK + g, v, flag, g, mask_id(p, g), p->after[g]);
    j->busy = before;
  }
}
static void write_flags(struct jit *j, const struct plan *p, const u32 *holds) {
  const struct inst *const i = &p->s->i;
  const u32 bits = (i->flag & 1) * 16 + i->first, at = ARF0 + FLAGS + (i->flag >> 1) * 4;
  const bool some = p->predicated || (p->masked && !j->all);
  if (p->even || i->lanes == 1) x2(j, V_STORE1, holds[0], host(RDX));
  else
    for (u32 g = p->groups; g-- > 0;) {
      v2(j, V_MASK, g == p->groups - 1u ? RDX : RAX, host(holds[g]));
      if (g == p->groups - 1u) continue;
      shift(j, S_LEFT, RDX, 8);
      gr(j, OR, RDX, host(RAX));
    }
  if (i->lanes == 1) {
    const struct rm to = thread_at(at + bits / 16 * 2);
    gr(j, MOVZX16, RCX, to);
    gi(j, I_AND, host(RDX), 1);
    shift(j, S_LEFT, RDX, bits % 16);
    gi(j, I_AND, host(RCX), ~BIT(bits % 16));
    gr(j, OR, RCX, host(RDX));
    g16(j, MOV_TO, RCX, to);
  } else {
    const struct rm to = thread_at(at + bits / 8);
    u32 from = RDX;
    if (some) {
      jit_mask(j, i, p->predicated);
      gr(j, i->lanes == 8 ? MOVZX8 : i->lanes == 16 ? MOVZX16 : MOV, RCX, to);
      gr(j, XOR, RDX, host(RCX));
      gr(j, AND, RDX, host(RAX));
      gr(j, XOR, RCX, host(RDX));
      from = RCX;
    }
    if (i->lanes == 16) g16(j, MOV_TO, from, to);
    else gr(j, i->lanes == 8 ? MOV8_TO : MOV_TO, from, to);
  }
  const u32 first = bits / 8, many = i->lanes < 8 ? 1 : i->lanes / 8;
  for (u32 b = 0; b < many; b++) {
    const u32 key = KEY_FLAG + (i->flag >> 1) * 4 + first + b;
    if (j->where[key] >= 0) forget(j, (u32)j->where[key]);
  }
}
/** The conditions of lanes that ran are what the flags say now: it may be asked for soon. */
static void remember_flags(struct jit *j, const struct plan *p, const u32 *holds) {
  if (p->s->i.lanes < 8 || p->predicated) return;
  for (u32 g = 0; g < p->groups; g++) {
    if (p->flags_after[g] >= NOT_HERE) continue;
    const u32 before = j->busy, r = take(j);
    v2(j, V_LOAD, r, host(holds[g]));
    keep(j, r, KEY_FLAG + flag_byte(&p->s->i) + g, p->flags_after[g]);
    j->hold[r].partial = p->masked && !j->all;
    j->hold[r].mask = (u8)(p->s->i.first / 8 + g);
    j->busy = before;
  }
}

/** 32 bits by 32 (or 16), all 64 of it: the accumulator's, and what goes on from there. */
static void wide(struct jit *j, const struct plan *p) {
  const struct inst *const i = &p->s->i;
  const bool sign = type_signed(i->src[0].type), whole = i->op == OP_MUL || p->pair, some = p->masked && !j->all;
  const u32 times = sign ? VP_MUL64_SIGN : VP_MUL64;
  u32 low[2] = {0}, up[2] = {0};
  bool low_wanted[2], up_wanted[2];
  const u32 begin = j->busy;
  u32 results = 0;
  for (u32 g = 0; g < p->groups; g++) {
    const u32 id = mask_id(p, g), gone_so = some ? GONE_ACTIVE + id : GONE_ALL;
    low_wanted[g] = p->acc_after[g] != GONE_ALL && p->acc_after[g] != gone_so;
    up_wanted[g] = p->high_after[g] != GONE_ALL && p->high_after[g] != gone_so;
    const u32 by_mask = p->masked ? id : NOBODY;
    const u32 a = in_register(j, numbers(j, p, 0, g, by_mask)), b = in_register(j, numbers(j, p, 1, g, by_mask));
    if (whole && !up_wanted[g] && i->op != OP_MACH) {
      low[g] = take(j);
      v3(j, VP_MUL, low[g], a, host(b));
      results |= BIT(low[g]);
      j->busy = begin | results;
      continue;
    }
    const u32 even = take(j), odd = take(j), t = take(j);
    u32 c = b;
    if (!whole) {
      c = take(j);
      by(j, sign ? BY_RIGHT_SIGN : BY_RIGHT, c, b, 16);
    }
    v3(j, times, even, a, host(c));
    by64(j, BY_RIGHT, odd, a, 32);
    by64(j, BY_RIGHT, t, c, 32);
    v3(j, times, odd, odd, host(t));
    if (!whole) {
      // To what's there: the lower halves of the accumulator's lanes, and the upper ones.
      const u32 l = in_register(j, chunk(j, (ARF0 + ACC) / CHUNK + g, by_mask, true));
      const u32 h = in_register(j, chunk(j, (ARF0 + ACC_HIGH) / CHUNK + g, by_mask, true));
      by64(j, BY_LEFT, even, even, 16);
      by64(j, BY_LEFT, odd, odd, 16);
      by64(j, BY_LEFT, t, h, 32);
      v3i(j, V_BLEND_D, t, l, host(t), 0xaa);
      v3(j, VP_ADD64, even, even, host(t));
      by64(j, BY_RIGHT, t, l, 32);
      v3i(j, V_BLEND_D, t, t, host(h), 0xaa);
      v3(j, VP_ADD64, odd, odd, host(t));
    }
    by64(j, BY_LEFT, t, odd, 32);
    v3i(j, V_BLEND_D, t, even, host(t), 0xaa);
    by64(j, BY_RIGHT, even, even, 32);
    v3i(j, V_BLEND_D, even, even, host(odd), 0xaa);
    low[g] = t;
    up[g] = even;
    results |= BIT(t) | BIT(even);
    j->busy = begin | results;
  }
  for (u32 g = 0; g < p->groups; g++) {
    const u32 id = mask_id(p, g);
    if (i->op != OP_MUL && p->to == H_CHUNKS) {
      const u32 r = take(j);
      v2(j, V_LOAD, r, host(i->op == OP_MACH ? up[g] : low[g]));
      give(j, p, p->to_at / CHUNK + g, r, NULL, g, id, p->after[g]);
    }
    const u32 l = (ARF0 + ACC) / CHUNK + g, h = (ARF0 + ACC_HIGH) / CHUNK + g;
    if (low_wanted[g]) give(j, p, l, low[g], NULL, g, id, p->acc_after[g]);
    else if (j->where[l] >= 0) j->hold[j->where[l]].next = p->acc_after[g];
    if (up_wanted[g]) give(j, p, h, up[g], NULL, g, id, p->high_after[g]);
    else if (j->where[h] >= 0) j->hold[j->where[h]].next = p->high_after[g];
  }
}

void jit_lanes(struct jit *j, const struct plan *p, u32 n) {
  const struct inst *const i = &p->s->i;
  j->now = n;
  j->busy = 0;
  if (p->sort == WIDE) wide(j, p);
  else {
    u32 result[4], holds[4], flag[4] = {0};
    const u32 groups = p->even ? 1 : p->groups;
    for (u32 g = 0; g < groups; g++) {
      const u32 before = j->busy, id = p->sort == LONG ? 4 + i->first / 4 + g : i->first / 8 + g;
      const u32 r = reckon(j, p, g, p->masked ? id : NOBODY);
      if (i->saturate && type_float(i->dst.type) && i->op != OP_CMP) {
        const u32 zero = take(j);
        v3(j, V_XOR, zero, zero, host(zero));
        v3(j, V_MAX, r, r, host(zero));
        v3(j, V_MIN, r, r, constant32(j, 0x3f800000));
      }
      result[g] = r;
      j->busy = before | BIT(r);
    }
    for (u32 g = groups; g < p->groups; g++) result[g] = result[0];
    if (p->predicated && p->conditional)
      for (u32 g = 0; g < p->groups; g++) flag[g] = flags_of(j, flag_byte(i) + g, p->masked && !j->all ? i->first / 8 + g : NOBODY);
    if (p->conditional) {
      const bool floats = type_float(i->dst.type);
      const u32 before = j->busy;
      u32 all = 0;
      for (u32 g = 0; g < p->groups; g++) {
        if (i->op == OP_CMP || g >= groups) holds[g] = i->op == OP_CMP ? result[g] : holds[0];
        else {
          const u32 zero = take(j);
          v3(j, V_XOR, zero, zero, host(zero));
          holds[g] = compared(j, i->cond, host(result[g]), host(zero), floats, type_signed(i->dst.type));
        }
        all |= BIT(holds[g]);
        j->busy = before | all;
      }
      write_flags(j, p, holds);
      remember_flags(j, p, holds);
    }
    write_results(j, p, result, flag);
  }
  // What it read, and what of that's wanted again.
  for (u32 k = 0; k < sources_of(p); k++) {
    if (p->from[k] == H_CONST || p->from[k] == H_ONE || p->from[k] == H_EACH || p->from[k] == H_LANE) continue;
    for (u32 g = 0; g < p->groups; g++) {
      u32 bytes;
      const int r = j->where[source_at(p, k, g, &bytes) / CHUNK];
      // (Not if it's been written since.)
      if (r >= 0 && j->hold[r].next == n) j->hold[r].next = p->next[k][g];
    }
  }
  for (u32 r = 2; r < 16; r++)
    if (j->hold[r].key != NOBODY && gone(&j->hold[r])) forget(j, r);
}
#endif
