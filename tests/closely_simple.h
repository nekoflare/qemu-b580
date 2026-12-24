// What eu_closely.c and eu_waits.c find out, found out in the simplest way:
// for each byte of all registers it's kept who wrote it last, and who of each
// pipe read it last, and each instruction goes through all bytes it's of. It's
// what the card itself had at first. It's slow, and easy to see to be what the
// rules say. tests/closely.c holds the present way against it.
#pragma once
#include "../src/eu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** As eu_say(), but it's kept, to be compared. */
static void heard(struct card *c, struct thread *t, struct step *s, enum kind kind, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

// ------------------------------------------------------------------ waiting

enum { BYTES = ARF0 + ARF_BYTES, SIMPLE_TOKENS = 32 };
struct simple_board {
  /** Instructions begun in each pipe, and how many of them are known to be done. */
  u32 begun[PIPES], done[PIPES];
  /** Who wrote each byte last: which pipe, and its how manieth. */
  u8 writer[BYTES];
  u32 wrote[BYTES];
  /** The last of each pipe that read it. */
  u32 read[PIPES][BYTES];
  struct {
    /** What it will write, and what it reads: from, to. */
    u32 to[2], from[3][2];
    /** Of a message: to whom, and its how manieth it was of all. */
    u32 sfid, order;
  } tokens[SIMPLE_TOKENS];
  u32 messages;
  char words[160];
};
/** So many instructions of a pipe back one is surely done, though nobody waited: brw goes by it (jay by 11, 11, 15 and 18, as IGC). */
static const u8 SURE[PIPES] = {0, 10, 10, 14, 10};
static const char NAMES[PIPES] = {0, 'F', 'I', 'L', 'M'};

static struct simple_board *simple_new(void) {
  struct simple_board *b = calloc(1, sizeof *b);
  if (b == NULL) bug("no memory");
  return b;
}
static void simple_jumped(struct simple_board *b) { memcpy(b->done, b->begun, sizeof b->done); }
static void simple_clear(struct simple_board *b) {
  // (Numbers go on: nothing that was written has to be forgotten.)
  if (b->begun[FLOATS] > ONES / 2 || b->begun[INTS] > ONES / 2 || b->begun[LONGS] > ONES / 2 || b->begun[MATHS] > ONES / 2)
    memset(b, 0, sizeof *b);
  simple_jumped(b);
  memset(b->tokens, 0, sizeof b->tokens);
}

static u32 simple_pipe_of(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_DPAS || i->form == FORM_NOP || i->op == OP_SYNC) return NO_PIPE;
  if (i->op == OP_MATH) return MATHS;
  if (i->form == FORM_BRANCH) return INTS;
  return i->dst.type == DF ? LONGS : type_float(i->dst.type) ? FLOATS : INTS;
}
/** Pipes it waits for if it doesn't say which: by its sources, about which the two compilers think differently. */
static u32 simple_unsaid(const struct inst *i) {
  u32 all = 0;
  for (u32 k = 0; k < i->sources; k++) {
    const u32 t = i->src[k].type;
    if (i->src[k].file == ARF && i->src[k].nr == 0) continue;
    // (Of q brw means the pipe for 64 bits, Intel's compiler the one for integers, where it's done.)
    all |= t == DF ? BIT(LONGS) : type_float(t) ? BIT(FLOATS) : type_size(t) == 8 ? BIT(LONGS) | BIT(INTS) : BIT(INTS);
  }
  return all;
}
static bool simple_within(const u32 r[2], u32 at) { return at >= r[0] && at < r[1]; }
static bool simple_pending(const struct simple_board *b, u32 at) {
  const u32 w = b->writer[at];
  return w != NO_PIPE && b->wrote[at] > b->done[w] && b->wrote[at] + SURE[w] > b->begun[w];
}
/** Of accumulators and address registers the hardware knows itself what's under way in one pipe. */
static bool simple_known(u32 at) { return at >= ARF0 + ACC && at < ARF0 + MASK; }
/**
 * And of flags in all of them, says Intel's compiler: it never waits for one that a comparison of floats makes. Mesa's two do, and
 * jay says that has to be. As that can't be told from here, nothing's said of it.
 */
static bool simple_flag(u32 at) { return at >= ARF0 + FLAGS && at < ARF0 + ADDRESS; }

static bool simple_read_early(struct simple_board *b, u32 at, u32 pipe, const char *who, u32 n) {
  char what[40];
  what[0] = 0;
  for (u32 k = 0; k < SIMPLE_TOKENS && what[0] == 0; k++)
    if (simple_within(b->tokens[k].to, at)) snprintf(what, sizeof what, "{$%u.dst}", k);
  if (what[0] == 0) {
    const u32 w = b->writer[at];
    if (!simple_pending(b, at) || simple_flag(at) || (w == pipe && simple_known(at))) return false;
    snprintf(what, sizeof what, "{%c@%u}", NAMES[w], b->begun[w] + 1 - b->wrote[at]);
  }
  snprintf(b->words, sizeof b->words, who, n);
  const size_t used = strlen(b->words);
  snprintf(b->words + used, sizeof b->words - used, " has to wait (%s): it may get what was there before", what);
  return true;
}
static bool simple_written_early(struct simple_board *b, u32 at, u32 pipe) {
  for (u32 k = 0; k < SIMPLE_TOKENS; k++) {
    if (simple_within(b->tokens[k].to, at)) {
      snprintf(b->words, sizeof b->words, "what it writes has to wait for what writes there too ({$%u.dst}): that may come after it", k);
      return true;
    }
    if (simple_within(b->tokens[k].from[0], at) || simple_within(b->tokens[k].from[1], at) || simple_within(b->tokens[k].from[2], at)) {
      snprintf(b->words, sizeof b->words, "what it writes has to wait until what was there has been read ({$%u.src}): that may get the new", k);
      return true;
    }
  }
  const u32 w = b->writer[at];
  if (w != pipe && simple_pending(b, at)) {
    snprintf(b->words, sizeof b->words, "what it writes has to wait for what writes there too ({%c@%u}): that may come after it", NAMES[w],
             b->begun[w] + 1 - b->wrote[at]);
    return true;
  }
  for (u32 p = FLOATS; p < PIPES; p++)
    if (p != pipe && b->read[p][at] > b->done[p] && b->read[p][at] + SURE[p] > b->begun[p]) {
      snprintf(b->words, sizeof b->words, "what it writes has to wait until what was there has been read ({%c@%u}): that may get the new", NAMES[p],
               b->begun[p] + 1 - b->read[p][at]);
      return true;
    }
  return false;
}

/**
 * What messages are made of is read in their order, by each unit: whoever knows that one was read, or answered, knows it of all
 * those before it to the same. (Intel's compiler counts on it.)
 */
static void simple_read_until(struct simple_board *b, u32 token) {
  const u32 sfid = b->tokens[token].sfid, order = b->tokens[token].order;
  for (u32 k = 0; k < SIMPLE_TOKENS && sfid != TO_NULL; k++)
    if (b->tokens[k].sfid == sfid && b->tokens[k].order < order) memset(b->tokens[k].from, 0, sizeof b->tokens[k].from);
}
static void simple_waited(struct simple_board *b, const struct inst *i) {
  const struct wait *const w = &i->wait;
  if (w->distance != 0) {
    const u32 which = w->pipe == ALL_PIPES ? ONES : w->pipe != NO_PIPE ? BIT(w->pipe) : simple_unsaid(i);
    for (u32 p = FLOATS; p < PIPES; p++)
      if (which >> p & 1 && b->begun[p] + 1 > b->done[p] + w->distance) b->done[p] = b->begun[p] + 1 - w->distance;
  }
  // (Who has a token again waits for who had it.)
  if (w->mode != T_NONE) simple_read_until(b, w->token);
  if (w->mode == T_DST || w->mode == T_SET) memset(&b->tokens[w->token], 0, sizeof b->tokens[0]);
  if (w->mode == T_SRC) memset(b->tokens[w->token].from, 0, sizeof b->tokens[0].from);
  if (i->op != OP_SYNC || (i->function != S_ALLWR && i->function != S_ALLRD)) return;
  const u32 mask = i->src[0].file == IMM ? (u32)i->src[0].imm : ONES;
  for (u32 k = 0; k < SIMPLE_TOKENS; k++) {
    if (!(mask >> k & 1)) continue;
    simple_read_until(b, k);
    if (i->function == S_ALLWR) memset(&b->tokens[k], 0, sizeof b->tokens[0]);
    else memset(b->tokens[k].from, 0, sizeof b->tokens[0].from);
  }
}

/** The systolic array's: waited for by a token, as messages are. */
static const char *simple_systolic(struct simple_board *b, const struct inst *i) {
  const u32 row = 16 * type_size(i->dst.type);
  const u32 begins[4] = {i->src[1].nr * GRF_BYTES, i->src[2].nr * GRF_BYTES + i->src[2].sub, i->src[0].nr * GRF_BYTES + i->src[0].sub,
                         i->dst.nr * GRF_BYTES + i->dst.sub};
  const u32 bytes[4] = {i->depth * GRF_BYTES, i->repeat * i->depth * 4u, i->src[0].file == GRF ? i->repeat * 16 * type_size(i->src[0].type) : 0,
                        i->repeat * row};
  static const u8 WHICH[3] = {1, 2, 0};
  bool early = false;
  for (u32 k = 0; k < 4; k++)
    for (u32 at = begins[k]; at < begins[k] + bytes[k] && at < ARF0 && !early; at += 2)
      early = k < 3 ? simple_read_early(b, at, NO_PIPE, "source %u", WHICH[k]) : simple_written_early(b, at, NO_PIPE);
  for (u32 at = begins[3]; at < begins[3] + bytes[3] && at < ARF0; at++) b->writer[at] = NO_PIPE;
  if (i->wait.mode == T_SET && i->wait.token < SIMPLE_TOKENS) {
    b->tokens[i->wait.token].to[0] = begins[3];
    b->tokens[i->wait.token].to[1] = begins[3] + bytes[3];
    for (u32 k = 0; k < 3; k++) {
      b->tokens[i->wait.token].from[k][0] = begins[k];
      b->tokens[i->wait.token].from[k][1] = begins[k] + bytes[k];
    }
  } else if (!early) {
    snprintf(b->words, sizeof b->words, "dpas needs a token ($0 to $15), so that what comes of it can be waited for");
    early = true;
  }
  return early ? b->words : NULL;
}

static const char *simple_step(struct simple_board *b, const struct thread *t, const struct inst *i, u32 mask, const struct sent *m) {
  simple_waited(b, i);
  if (i->op == OP_SYNC || i->form == FORM_NOP) return NULL;
  const u32 pipe = simple_pipe_of(i);
  bool early = false;
  if (i->wait.mode != T_NONE && i->wait.token >= (t->grfs > 128 ? 32 : 16)) {
    snprintf(b->words, sizeof b->words, "there are 16 tokens, with 128 registers, and it names $%u", i->wait.token);
    early = true;
  }
  u16 from[3][256], to[256], flags[8];
  u32 many[3] = {0}, written = 0, flagged = 0;

  // Flags it writes, or reads as its predicate.
  const u32 f = ARF0 + FLAGS + i->flag * 2 + i->first / 8, bytes = i->lanes > 8 ? i->lanes / 8 : 1;
  if (m != NULL) {
    // (For a0, where its descriptors may be, brw waits; jay never does, and Intel's compiler not always.)
    for (u32 k = 0; k < 2; k++)
      for (u32 at = m->from[k]; at < m->from[k] + m->used[k] && !early; at += 2)
        early = simple_read_early(b, at, NO_PIPE, "its payload %u", k);
    // (So what the ones before it are made of has been read before this one's answer comes.)
    for (u32 k = 0; k < SIMPLE_TOKENS; k++)
      for (u32 n = 0; n < 2 && b->tokens[k].sfid == m->sfid; n++)
        if (b->tokens[k].from[n][0] < m->to + m->to_bytes && m->to < b->tokens[k].from[n][1])
          memset(b->tokens[k].from[n], 0, sizeof b->tokens[k].from[n]);
    for (u32 at = m->to; at < m->to + m->to_bytes && !early; at += 2) early = simple_written_early(b, at, NO_PIPE);
    for (u32 at = m->to; at < m->to + m->to_bytes; at++) b->writer[at] = NO_PIPE;
    if (i->wait.mode == T_SET && i->wait.token < SIMPLE_TOKENS) {
      b->tokens[i->wait.token].sfid = m->sfid;
      b->tokens[i->wait.token].order = ++b->messages;
      b->tokens[i->wait.token].to[0] = m->to;
      b->tokens[i->wait.token].to[1] = m->to + m->to_bytes;
      for (u32 k = 0; k < 2; k++) {
        b->tokens[i->wait.token].from[k][0] = m->from[k];
        b->tokens[i->wait.token].from[k][1] = m->from[k] + m->bytes[k];
      }
    } else if (!i->ends && !early) {
      snprintf(b->words, sizeof b->words, "a message needs a token ($0 to $15), so that what comes of it can be waited for");
      early = true;
    }
    return early ? b->words : NULL;
  }
  if (i->form == FORM_DPAS) return simple_systolic(b, i);
  if (i->form == FORM_BRANCH) {
    const u32 now = ++b->begun[pipe];
    if (i->predicate != P_NONE)
      for (u32 k = 0; k < bytes; k++) b->read[pipe][f + k] = now;
    // (After an if or a loop jay takes what's inside for done, whether anybody jumped there or not.)
    if (i->op == OP_ENDIF || i->op == OP_WHILE) simple_jumped(b);
    return early ? b->words : NULL;
  }
  for (u32 k = 0; k < i->sources; k++) {
    if (i->src[k].indirect)
      for (u32 n = 0; n < 2 && !early; n++)
        early = simple_read_early(b, ARF0 + ADDRESS + (i->src[k].sub & 15u) * 2 + n, pipe, "the address of source %u", k);
    many[k] = eu_bytes(t, i, &i->src[k], true, mask, from[k]);
    for (u32 n = 0; n < many[k] && !early; n++) early = simple_read_early(b, from[k][n], pipe, "source %u", k);
  }
  const bool sums = i->op == OP_MAC || i->op == OP_MACH || i->op == OP_MACL;
  if (sums && !early) early = simple_read_early(b, ARF0 + ACC, pipe, "the accumulator", 0);
  written = eu_bytes(t, i, &i->dst, false, mask, to);
  if (i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL)
    for (u32 k = 0; k < bytes; k++) flags[flagged++] = (u16)(f + k);
  for (u32 n = 0; n < written && !early; n++) early = simple_written_early(b, to[n], pipe);
  for (u32 n = 0; n < flagged && !early; n++) early = simple_written_early(b, flags[n], pipe);

  // It's begun.
  if (pipe != NO_PIPE) {
    const u32 now = ++b->begun[pipe];
    for (u32 k = 0; k < i->sources; k++)
      for (u32 n = 0; n < many[k]; n++) b->read[pipe][from[k][n]] = now;
    if (i->predicate != P_NONE)
      for (u32 k = 0; k < bytes; k++) b->read[pipe][f + k] = now;
    for (u32 n = 0; n < written; n++) {
      b->writer[to[n]] = (u8)pipe;
      b->wrote[to[n]] = now;
    }
    for (u32 n = 0; n < flagged; n++) {
      b->writer[flags[n]] = (u8)pipe;
      b->wrote[flags[n]] = now;
    }
    if (sums)
      for (u32 at = ARF0 + ACC; at < ARF0 + ACC + 64; at++) {
        b->read[pipe][at] = now;
        if (i->op == OP_MAC) continue;
        b->writer[at] = (u8)pipe;
        b->wrote[at] = now;
      }
  }
  return early ? b->words : NULL;
}

// --------------------------------------------------------------- registers

struct simple {
  struct card *c;
  struct thread *t;
  /** Lanes whose place is here. */
  u32 active;
  struct simple_board *board;
  /** Bytes of the registers that an instruction was to write, a bit each, though maybe not for any lane that ran. */
  u64 meant[REGISTERS];
};
static void simple_mark(struct thread *t, u32 at, u32 n) {
  for (; n > 0; at++, n--) t->written[at / 64] |= BIT64(at % 64);
}
static bool simple_written(const struct thread *t, u32 at) { return t->written[at / 64] >> (at % 64) & 1; }
static void simple_look_at_flag(struct simple *r, struct step *s) {
  const struct inst *const i = &s->i;
  if (i->predicate != P_NONE && r->active != 0 && !simple_written(r->t, ARF0 + FLAGS + i->flag * 2 + i->first / 8))
    heard(r->c, r->t, s, WRONG, "its predicate is a flag that nothing was written to");
}
/**
 * It only moves what's there, whatever that is: values that are "undefined" go through code so, where branches meet, and nothing comes
 * of them. What it writes counts as written then as far as what it read does; whoever computes with it, or sends it, is told.
 */
static bool simple_copies(const struct inst *i) {
  const struct operand *const d = &i->dst;
  if ((i->op != OP_MOV && (i->op != OP_SEL || i->predicate == P_NONE)) || i->saturate || i->cond != C_NONE) return false;
  if (d->indirect || (d->file == ARF && d->nr >> 4 != A_ACC)) return false;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == IMM) continue;
    if (o->negate || o->abs || o->indirect || (o->file == ARF && o->nr >> 4 != A_ACC)) return false;
    if (type_size(o->type) != type_size(d->type) || type_float(o->type) != type_float(d->type)) return false;
  }
  return true;
}
static void simple_copy_what_is_known(struct thread *t, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  const u32 size = type_size(i->dst.type), first = i->op == OP_SEL ? eu_predicated(t, s) : ONES;
  // (All that's read first: it may be what's written.)
  bool known[LANES][8];
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    const struct operand *const o = &i->src[first >> n & 1 ? 0 : 1];
    const i32 p = o->file == IMM ? -1 : eu_lane(t, i, o, true, n);
    for (u32 b = 0; b < size; b++) known[n][b] = p < 0 || simple_written(t, (u32)p + b);
  }
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    const i32 p = eu_lane(t, i, &i->dst, false, n);
    for (u32 b = 0; b < size && p >= 0; b++) {
      const u32 at = (u32)p + b;
      if (known[n][b]) t->written[at / 64] |= BIT64(at % 64);
      else t->written[at / 64] &= ~BIT64(at % 64);
    }
  }
}
/** Whether what's read was ever written. */
static void simple_look_at_sources(struct simple *r, struct step *s, u32 mask) {
  struct thread *const t = r->t;
  const struct inst *const i = &s->i;
  u16 at[256];
  if (mask == 0 || simple_copies(i)) return;
  for (u32 k = 0; k < i->sources; k++) {
    // (Something xor itself is 0, whatever it was, and is itself.)
    if ((i->op == OP_XOR || (i->op == OP_CMP && !type_float(i->src[0].type))) && k == 0 && i->src[0].file == GRF &&
        memcmp(&i->src[0], &i->src[1], sizeof i->src[0]) == 0)
      return;
    // (Of sel's two each lane takes one, and nothing comes of the other.)
    const u32 lanes = i->op != OP_SEL || i->predicate == P_NONE ? mask : k == 0 ? mask & eu_predicated(t, s) : mask & ~eu_predicated(t, s);
    if (lanes == 0) continue;
    const u32 n = eu_bytes(t, i, &i->src[k], true, lanes, at);
    if (i->src[k].file != IMM && (i->src[k].indirect || i->src[k].nr >> 4 != A_NULL || i->src[k].file == GRF) && n == 0)
      heard(r->c, t, s, WRONG, "source %u is of no register", k);
    // One for whichever lanes ("NoMask") may read what those that don't run left out, and nothing comes of that.
    bool any = false;
    // Nor may much come of the upper half of a flag register, if the lower one is what's wanted.
    const bool flag = i->src[k].file == ARF && i->src[k].nr >> 4 == A_FLAG;
    for (u32 b = 0; b < n && ((i->no_mask && i->lanes > 1) || flag) && !any; b++)
      any = simple_written(t, at[b]) || (r->meant[at[b] / 64] >> (at[b] % 64) & 1);
    for (u32 b = 0; b < n && !any; b++) {
      if (simple_written(t, at[b])) continue;
      if (at[b] < ARF0) heard(r->c, t, s, WRONG, "source %u: nothing was ever written to r%u.%u (byte)", k, at[b] / 64, at[b] % 64);
      else heard(r->c, t, s, WRONG, "source %u: nothing was ever written to that register", k);
      break;
    }
  }
}
static void simple_look_at_result(struct simple *r, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  u16 at[256];
  u32 n;
  if (mask != s->all) {
    n = eu_bytes(r->t, i, &i->dst, false, s->all, at);
    for (u32 b = 0; b < n; b++) r->meant[at[b] / 64] |= BIT64(at[b] % 64);
  }
  if (simple_copies(i)) {
    if (i->dst.file == GRF || i->dst.nr >> 4 != A_NULL) simple_copy_what_is_known(r->t, s, mask);
    return;
  }
  n = eu_bytes(r->t, i, &i->dst, false, mask, at);
  for (u32 b = 0; b < n; b++) r->t->written[at[b] / 64] |= BIT64(at[b] % 64);
  if (i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL)
    simple_mark(r->t, ARF0 + FLAGS + i->flag * 2 + i->first / 8, i->lanes > 8 ? i->lanes / 8 : 1);
  if (i->op == OP_MACH || i->op == OP_MACL || i->op == OP_ADDC || i->op == OP_SUBB) simple_mark(r->t, ARF0 + ACC, 64);
  if (i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM))
    simple_mark(r->t, ARF0 + FLAGS + i->flag * 2 + i->first / 8, i->lanes > 8 ? i->lanes / 8 : 1);
}
