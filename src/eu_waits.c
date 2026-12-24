// What has to be waited for, and whether it was. On Xe2 instructions of
// several pipes, and messages, are under way at once, and nothing in the
// hardware keeps one from reading a register that another has yet to write:
// each says what it waits for ("SWSB"). One that doesn't, but should, reads
// something else on the card, now and then.
//
// The rules are those that Mesa's compilers go by when they put the waits
// there (brw_lower_scoreboard.cpp, jay_lower_scoreboard.c). Where the two
// differ, the one that waits less is taken for right: nobody's to be told of a
// mistake that isn't one. An instruction that waits keeps all after it
// waiting, so what was waited for once is done, for everybody.
#include "eu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BYTES = ARF0 + ARF_BYTES, TOKENS = 32 };
struct board {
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
  } tokens[TOKENS];
  u32 messages;
  char words[160];
};
/** So many instructions of a pipe back one is surely done, though nobody waited: brw goes by it (jay by 11, 11, 15 and 18, as IGC). */
static const u8 SURE[PIPES] = {0, 10, 10, 14, 10};
static const char NAMES[PIPES] = {0, 'F', 'I', 'L', 'M'};

struct board *eu_board_new(void) {
  struct board *b = calloc(1, sizeof *b);
  if (b == NULL) bug("no memory");
  return b;
}
void eu_board_jumped(struct board *b) { memcpy(b->done, b->begun, sizeof b->done); }
void eu_board_clear(struct board *b) {
  // (Numbers go on: nothing that was written has to be forgotten.)
  if (b->begun[FLOATS] > ONES / 2 || b->begun[INTS] > ONES / 2 || b->begun[LONGS] > ONES / 2 || b->begun[MATHS] > ONES / 2)
    memset(b, 0, sizeof *b);
  eu_board_jumped(b);
  memset(b->tokens, 0, sizeof b->tokens);
}

static u32 pipe_of(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_DPAS || i->form == FORM_NOP || i->op == OP_SYNC) return NO_PIPE;
  if (i->op == OP_MATH) return MATHS;
  if (i->form == FORM_BRANCH) return INTS;
  return i->dst.type == DF ? LONGS : type_float(i->dst.type) ? FLOATS : INTS;
}
/** Pipes it waits for if it doesn't say which: by its sources, about which the two compilers think differently. */
static u32 unsaid(const struct inst *i) {
  u32 all = 0;
  for (u32 k = 0; k < i->sources; k++) {
    const u32 t = i->src[k].type;
    if (i->src[k].file == ARF && i->src[k].nr == 0) continue;
    // (Of q brw means the pipe for 64 bits, Intel's compiler the one for integers, where it's done.)
    all |= t == DF ? BIT(LONGS) : type_float(t) ? BIT(FLOATS) : type_size(t) == 8 ? BIT(LONGS) | BIT(INTS) : BIT(INTS);
  }
  return all;
}
static bool within(const u32 r[2], u32 at) { return at >= r[0] && at < r[1]; }
static bool pending(const struct board *b, u32 at) {
  const u32 w = b->writer[at];
  return w != NO_PIPE && b->wrote[at] > b->done[w] && b->wrote[at] + SURE[w] > b->begun[w];
}
/** Of accumulators and address registers the hardware knows itself what's under way in one pipe. */
static bool known(u32 at) { return at >= ARF0 + ACC && at < ARF0 + MASK; }
/**
 * And of flags in all of them, says Intel's compiler: it never waits for one that a comparison of floats makes. Mesa's two do, and
 * jay says that has to be. As that can't be told from here, nothing's said of it.
 */
static bool flag(u32 at) { return at >= ARF0 + FLAGS && at < ARF0 + ADDRESS; }

static bool read_early(struct board *b, u32 at, u32 pipe, const char *who, u32 n) {
  char what[40];
  what[0] = 0;
  for (u32 k = 0; k < TOKENS && what[0] == 0; k++)
    if (within(b->tokens[k].to, at)) snprintf(what, sizeof what, "{$%u.dst}", k);
  if (what[0] == 0) {
    const u32 w = b->writer[at];
    if (!pending(b, at) || flag(at) || (w == pipe && known(at))) return false;
    snprintf(what, sizeof what, "{%c@%u}", NAMES[w], b->begun[w] + 1 - b->wrote[at]);
  }
  snprintf(b->words, sizeof b->words, who, n);
  const size_t used = strlen(b->words);
  snprintf(b->words + used, sizeof b->words - used, " has to wait (%s): it may get what was there before", what);
  return true;
}
static bool written_early(struct board *b, u32 at, u32 pipe) {
  for (u32 k = 0; k < TOKENS; k++) {
    if (within(b->tokens[k].to, at)) {
      snprintf(b->words, sizeof b->words, "what it writes has to wait for what writes there too ({$%u.dst}): that may come after it", k);
      return true;
    }
    if (within(b->tokens[k].from[0], at) || within(b->tokens[k].from[1], at) || within(b->tokens[k].from[2], at)) {
      snprintf(b->words, sizeof b->words, "what it writes has to wait until what was there has been read ({$%u.src}): that may get the new", k);
      return true;
    }
  }
  const u32 w = b->writer[at];
  if (w != pipe && pending(b, at)) {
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
static void read_until(struct board *b, u32 token) {
  const u32 sfid = b->tokens[token].sfid, order = b->tokens[token].order;
  for (u32 k = 0; k < TOKENS && sfid != TO_NULL; k++)
    if (b->tokens[k].sfid == sfid && b->tokens[k].order < order) memset(b->tokens[k].from, 0, sizeof b->tokens[k].from);
}
static void waited(struct board *b, const struct inst *i) {
  const struct wait *const w = &i->wait;
  if (w->distance != 0) {
    const u32 which = w->pipe == ALL_PIPES ? ONES : w->pipe != NO_PIPE ? BIT(w->pipe) : unsaid(i);
    for (u32 p = FLOATS; p < PIPES; p++)
      if (which >> p & 1 && b->begun[p] + 1 > b->done[p] + w->distance) b->done[p] = b->begun[p] + 1 - w->distance;
  }
  // (Who has a token again waits for who had it.)
  if (w->mode != T_NONE) read_until(b, w->token);
  if (w->mode == T_DST || w->mode == T_SET) memset(&b->tokens[w->token], 0, sizeof b->tokens[0]);
  if (w->mode == T_SRC) memset(b->tokens[w->token].from, 0, sizeof b->tokens[0].from);
  if (i->op != OP_SYNC || (i->function != S_ALLWR && i->function != S_ALLRD)) return;
  const u32 mask = i->src[0].file == IMM ? (u32)i->src[0].imm : ONES;
  for (u32 k = 0; k < TOKENS; k++) {
    if (!(mask >> k & 1)) continue;
    read_until(b, k);
    if (i->function == S_ALLWR) memset(&b->tokens[k], 0, sizeof b->tokens[0]);
    else memset(b->tokens[k].from, 0, sizeof b->tokens[0].from);
  }
}

/** The systolic array's: waited for by a token, as messages are. */
static const char *systolic(struct board *b, const struct inst *i) {
  const u32 row = 16 * type_size(i->dst.type);
  const u32 begins[4] = {i->src[1].nr * GRF_BYTES, i->src[2].nr * GRF_BYTES + i->src[2].sub, i->src[0].nr * GRF_BYTES + i->src[0].sub,
                         i->dst.nr * GRF_BYTES + i->dst.sub};
  const u32 bytes[4] = {i->depth * GRF_BYTES, i->repeat * i->depth * 4u, i->src[0].file == GRF ? i->repeat * 16 * type_size(i->src[0].type) : 0,
                        i->repeat * row};
  static const u8 WHICH[3] = {1, 2, 0};
  bool early = false;
  for (u32 k = 0; k < 4; k++)
    for (u32 at = begins[k]; at < begins[k] + bytes[k] && at < ARF0 && !early; at += 2)
      early = k < 3 ? read_early(b, at, NO_PIPE, "source %u", WHICH[k]) : written_early(b, at, NO_PIPE);
  for (u32 at = begins[3]; at < begins[3] + bytes[3] && at < ARF0; at++) b->writer[at] = NO_PIPE;
  if (i->wait.mode == T_SET && i->wait.token < TOKENS) {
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

const char *eu_board_step(struct board *b, const struct thread *t, const struct inst *i, u32 mask, const struct sent *m) {
  waited(b, i);
  if (i->op == OP_SYNC || i->form == FORM_NOP) return NULL;
  const u32 pipe = pipe_of(i);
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
        early = read_early(b, at, NO_PIPE, "its payload %u", k);
    // (So what the ones before it are made of has been read before this one's answer comes.)
    for (u32 k = 0; k < TOKENS; k++)
      for (u32 n = 0; n < 2 && b->tokens[k].sfid == m->sfid; n++)
        if (b->tokens[k].from[n][0] < m->to + m->to_bytes && m->to < b->tokens[k].from[n][1]) memset(b->tokens[k].from[n], 0, sizeof b->tokens[k].from[n]);
    for (u32 at = m->to; at < m->to + m->to_bytes && !early; at += 2) early = written_early(b, at, NO_PIPE);
    for (u32 at = m->to; at < m->to + m->to_bytes; at++) b->writer[at] = NO_PIPE;
    if (i->wait.mode == T_SET && i->wait.token < TOKENS) {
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
  if (i->form == FORM_DPAS) return systolic(b, i);
  if (i->form == FORM_BRANCH) {
    const u32 now = ++b->begun[pipe];
    if (i->predicate != P_NONE)
      for (u32 k = 0; k < bytes; k++) b->read[pipe][f + k] = now;
    // (After an if or a loop jay takes what's inside for done, whether anybody jumped there or not.)
    if (i->op == OP_ENDIF || i->op == OP_WHILE) eu_board_jumped(b);
    return early ? b->words : NULL;
  }
  for (u32 k = 0; k < i->sources; k++) {
    if (i->src[k].indirect)
      for (u32 n = 0; n < 2 && !early; n++)
        early = read_early(b, ARF0 + ADDRESS + (i->src[k].sub & 15u) * 2 + n, pipe, "the address of source %u", k);
    many[k] = eu_bytes(t, i, &i->src[k], true, mask, from[k]);
    for (u32 n = 0; n < many[k] && !early; n++) early = read_early(b, from[k][n], pipe, "source %u", k);
  }
  const bool sums = i->op == OP_MAC || i->op == OP_MACH || i->op == OP_MACL;
  if (sums && !early) early = read_early(b, ARF0 + ACC, pipe, "the accumulator", 0);
  written = eu_bytes(t, i, &i->dst, false, mask, to);
  if (i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL)
    for (u32 k = 0; k < bytes; k++) flags[flagged++] = (u16)(f + k);
  for (u32 n = 0; n < written && !early; n++) early = written_early(b, to[n], pipe);
  for (u32 n = 0; n < flagged && !early; n++) early = written_early(b, flags[n], pipe);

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
