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
//
// Only the last few instructions of a pipe can be under way. So what's kept is
// a list of those, with the bytes each writes and reads, and for each register
// a bit for each of them that has something there: whether there's anything to
// wait for is then a look at a register's bits. Bits aren't taken out when
// their instruction is done, or another has its place in the list: that's
// found out, from the list, by who meets one. Only when something's wrong is
// it looked at byte by byte, for the words. tests/closely_simple.h has all
// this in its simplest form, and tests/closely.c sees to it that the same is
// said.
#include "eu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  TOKENS = 32,
  /** Instructions of each pipe that are kept: more than SURE has. */
  LAST = 16,
  KEPT = (PIPES - 1) * LAST,
};
_Static_assert(KEPT <= 64, "a register's bits are too few");
struct holder {
  /** What it will write, and what it reads: from, to. */
  u32 to[2], from[3][2];
  /** Of a message: to whom, and its how manieth it was of all. */
  u32 sfid, order;
};
struct board {
  /** Instructions begun in each pipe. */
  u32 begun[PIPES];
  /** Tokens that write something, and those that read something. */
  u32 writing, reading;
  /** Which of `last` aren't known to be done. */
  u64 active;
  /** For each register, which of `last` write and read some of it, and which tokens: those, and maybe more, that have been there before. */
  struct row {
    u64 wrote, read;
    u32 to, from;
  } rows[REGISTERS];
  struct holder tokens[TOKENS];
  u32 messages;
  char words[160];
  /** (If somebody else writes later what one of them writes, that's no longer in it.) */
  struct begun last[KEPT];
  struct piece room[KEPT][MOST];
};
/** So many instructions of a pipe back one is surely done, though nobody waited: brw goes by it (jay by 11, 11, 15 and 18, as IGC). */
static const u8 SURE[PIPES] = {0, 10, 10, 14, 10};
_Static_assert(LAST > 14, "it has to be known of all that aren't surely done");
static const char NAMES[PIPES] = {0, 'F', 'I', 'L', 'M'};

struct board *eu_board_new(void) {
  struct board *b = calloc(1, sizeof *b);
  if (b == NULL) bug("no memory");
  return b;
}
void eu_board_jumped(struct board *b) { b->active = 0; }
void eu_board_clear(struct board *b) {
  // (Numbers go on: nothing that was written has to be forgotten.)
  bool many = false;
  for (u32 p = FLOATS; p < PIPES; p++) many |= b->begun[p] > ONES / 2;
  if (many) memset(b->begun, 0, sizeof b->begun);
  b->active = 0;
  b->writing = b->reading = 0;
  memset(b->tokens, 0, sizeof b->tokens);
}

/** A pipe's part of `active`. */
static u64 all_of(u32 pipe) { return pipe == NO_PIPE ? 0 : 0xffffull << (pipe - 1) * LAST; }
static u32 place_in(u32 pipe, u32 number) { return (pipe - 1) * LAST + number % LAST; }
/** The last n of a pipe. */
static u64 last_ones(const struct board *b, u32 pipe, u32 n) {
  if (n >= LAST) return all_of(pipe);
  const u32 bits = (BIT(n) - 1) << (b->begun[pipe] + 1 - n) % LAST;
  return (u64)((bits | bits >> LAST) & 0xffff) << (pipe - 1) * LAST;
}
/** Bytes from..to, as far as they're in a row. */
static u64 bytes_in(u32 from, u32 to, u32 row) {
  const u32 begins = row * GRF_BYTES;
  if (from >= to || from >= begins + GRF_BYTES || to <= begins) return 0;
  const u64 low = from <= begins ? ~0ull : ~0ull << (from - begins), high = to >= begins + GRF_BYTES ? ~0ull : ~(~0ull << (to - begins));
  return low & high;
}
/** Of accumulators and address registers the hardware knows itself what's under way in one pipe. */
static bool known(u32 at) { return at >= ARF0 + ACC && at < ARF0 + MASK; }
/**
 * And of flags in all of them, says Intel's compiler: it never waits for one that a comparison of floats makes. Mesa's two do, and
 * jay says that has to be. As that can't be told from here, nothing's said of it.
 */
static bool flag(u32 at) { return at >= ARF0 + FLAGS && at < ARF0 + ADDRESS; }

// ------------------------------------------------------------- whether it is

/** Which bytes of a register those of `last` write (or read) that are in `which`. Whoever has none there has no bit there afterwards. */
static u64 bytes_of(const struct board *b, u64 *bits, u64 which, u32 row, bool reads) {
  u64 all = 0;
  for (u64 m = *bits & which; m != 0; m &= m - 1) {
    const struct begun *const e = &b->last[__builtin_ctzll(m)];
    const struct piece *const p = reads ? e->p + e->writes : e->p;
    u64 here = 0;
    for (u32 k = 0; k < (reads ? e->reads : e->writes); k++)
      if (p[k].row == row) here |= p[k].bytes;
    if (here == 0) *bits &= ~(m & -m);
    all |= here;
  }
  return all;
}
/** The same of tokens. */
static u64 bytes_of_tokens(const struct board *b, u32 *bits, u32 which, u32 row, bool reads) {
  u64 all = 0;
  for (u32 m = *bits & which; m != 0; m &= m - 1) {
    const struct holder *const k = &b->tokens[__builtin_ctz(m)];
    u64 here = 0;
    if (reads)
      for (u32 n = 0; n < 3; n++) here |= bytes_in(k->from[n][0], k->from[n][1], row);
    else here = bytes_in(k->to[0], k->to[1], row);
    if (here == 0) *bits &= ~(m & -m);
    all |= here;
  }
  return all;
}
/** Whether something that's under way has yet to write one of these bytes, which are read. */
static bool to_come(struct board *b, u32 pipe, u32 row, u64 bytes) {
  struct row *const r = &b->rows[row];
  if (((r->wrote & b->active) | (r->to & b->writing)) == 0) return false;
  if ((bytes_of_tokens(b, &r->to, b->writing, row, false) & bytes) != 0) return true;
  if (row >= GRFS) bytes &= ~bytes_in(ARF0 + FLAGS, ARF0 + ADDRESS, row);
  const u64 own = row < GRFS ? 0 : all_of(pipe);
  if ((bytes_of(b, &r->wrote, b->active & ~own, row, false) & bytes) != 0) return true;
  return own != 0 && (bytes_of(b, &r->wrote, b->active & own, row, false) & bytes & ~bytes_in(ARF0 + ACC, ARF0 + MASK, row)) != 0;
}
/** Whether something that's under way has yet to write or read one of these, which are written. */
static bool in_use(struct board *b, u32 pipe, u32 row, u64 bytes) {
  struct row *const r = &b->rows[row];
  const u64 others = b->active & ~all_of(pipe);
  if ((((r->wrote | r->read) & others) | (r->to & b->writing) | (r->from & b->reading)) == 0) return false;
  return ((bytes_of_tokens(b, &r->to, b->writing, row, false) | bytes_of_tokens(b, &r->from, b->reading, row, true) |
           bytes_of(b, &r->wrote, others, row, false) | bytes_of(b, &r->read, others, row, true)) &
          bytes) != 0;
}

// ----------------------------------------------------------------- the words

static bool within(const u32 r[2], u32 at) { return at >= r[0] && at < r[1]; }
/** The last of a pipe that's under way and writes (or reads) a byte; 0: there's none. */
static u32 last_at(const struct board *b, u32 pipe, u32 at, bool reads) {
  u32 last = 0;
  for (u64 m = b->active & all_of(pipe); m != 0; m &= m - 1) {
    const struct begun *const e = &b->last[__builtin_ctzll(m)];
    for (u32 k = reads ? e->writes : 0; k < (reads ? e->writes + e->reads : e->writes); k++)
      if (e->p[k].row == at / GRF_BYTES && (e->p[k].bytes >> at % GRF_BYTES & 1) && e->number > last) last = e->number;
  }
  return last;
}
static bool read_early(struct board *b, u32 at, u32 pipe, const char *who, u32 n) {
  char what[40];
  what[0] = 0;
  for (u32 k = 0; k < TOKENS && what[0] == 0; k++)
    if (within(b->tokens[k].to, at)) snprintf(what, sizeof what, "{$%u.dst}", k);
  if (what[0] == 0) {
    // (No more than one pipe has it: who wrote there last.)
    u32 w = FLOATS, number = 0;
    while (w < PIPES && (number = last_at(b, w, at, false)) == 0) w++;
    if (number == 0 || flag(at) || (w == pipe && known(at))) return false;
    snprintf(what, sizeof what, "{%c@%u}", NAMES[w], b->begun[w] + 1 - number);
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
  for (u32 reads = 0; reads < 2; reads++)
    for (u32 p = FLOATS; p < PIPES; p++) {
      const u32 number = p == pipe ? 0 : last_at(b, p, at, reads);
      if (number == 0) continue;
      snprintf(b->words, sizeof b->words,
               reads ? "what it writes has to wait until what was there has been read ({%c@%u}): that may get the new"
                     : "what it writes has to wait for what writes there too ({%c@%u}): that may come after it",
               NAMES[p], b->begun[p] + 1 - number);
      return true;
    }
  return false;
}

// -------------------------------------------------------------- what's begun

/** Something else writes there: what those before it that are in `which` write there doesn't matter any more. */
static void written_over(struct board *b, u64 which, u32 row, u64 bytes) {
  for (u64 m = b->rows[row].wrote & which; m != 0; m &= m - 1) {
    struct begun *const e = &b->last[__builtin_ctzll(m)];
    for (u32 k = 0; k < e->writes; k++)
      if (e->p[k].row == row) e->p[k].bytes &= ~bytes;
  }
}
struct begun *eu_board_next(struct board *b, const struct facts *f) {
  // (Who had that place is done.)
  const u32 number = b->begun[f->pipe] + 1, place = place_in(f->pipe, number);
  struct begun *const e = &b->last[place];
  e->number = number;
  e->p = f->large ? b->room[place] : e->few;
  return e;
}
static void begun(struct board *b, u32 pipe) {
  const u32 number = ++b->begun[pipe];
  b->active = (b->active & ~BIT64(place_in(pipe, number - SURE[pipe]))) | BIT64(place_in(pipe, number));
}
/** A message's answer, or the systolic array's: it's waited for by its token only. */
static void begin_answer(struct board *b, u32 from, u32 to) {
  for (u32 row = from / GRF_BYTES; row * GRF_BYTES < to; row++) written_over(b, b->active, row, bytes_in(from, to, row));
}
static void begin_token(struct board *b, u32 n) {
  const struct holder *const k = &b->tokens[n];
  if (k->to[0] < k->to[1]) b->writing |= BIT(n);
  for (u32 row = k->to[0] / GRF_BYTES; row < REGISTERS && row * GRF_BYTES < k->to[1]; row++)
    b->rows[row].to = (b->rows[row].to & b->writing) | BIT(n);
  for (u32 m = 0; m < 3; m++) {
    if (k->from[m][0] < k->from[m][1]) b->reading |= BIT(n);
    for (u32 row = k->from[m][0] / GRF_BYTES; row < REGISTERS && row * GRF_BYTES < k->from[m][1]; row++)
      b->rows[row].from = (b->rows[row].from & b->reading) | BIT(n);
  }
}

// ------------------------------------------------------------ what's waited for

static void was_read(struct board *b, u32 token) {
  memset(b->tokens[token].from, 0, sizeof b->tokens[token].from);
  b->reading &= ~BIT(token);
}
static void is_done(struct board *b, u32 token) {
  memset(&b->tokens[token], 0, sizeof b->tokens[token]);
  b->reading &= ~BIT(token);
  b->writing &= ~BIT(token);
}
/**
 * What messages are made of is read in their order, by each unit: whoever knows that one was read, or answered, knows it of all
 * those before it to the same. (Intel's compiler counts on it.)
 */
static void read_until(struct board *b, u32 token) {
  const u32 sfid = b->tokens[token].sfid, order = b->tokens[token].order;
  if (sfid == TO_NULL) return;
  for (u32 m = b->reading; m != 0; m &= m - 1) {
    const u32 k = (u32)__builtin_ctz(m);
    if (b->tokens[k].sfid == sfid && b->tokens[k].order < order) was_read(b, k);
  }
}
static void waited(struct board *b, const struct step *s) {
  const struct inst *const i = &s->i;
  const struct wait *const w = &i->wait;
  for (u32 m = b->active != 0 ? s->facts->waits : 0; m != 0; m &= m - 1) {
    const u32 p = (u32)__builtin_ctz(m);
    b->active &= ~all_of(p) | last_ones(b, p, w->distance - 1u);
  }
  // (Who has a token again waits for who had it.)
  if (w->mode != T_NONE) read_until(b, w->token);
  if (w->mode == T_DST || w->mode == T_SET) is_done(b, w->token);
  if (w->mode == T_SRC) was_read(b, w->token);
  if (i->op != OP_SYNC || (i->function != S_ALLWR && i->function != S_ALLRD)) return;
  const u32 mask = i->src[0].file == IMM ? (u32)i->src[0].imm : ONES;
  for (u32 k = 0; k < TOKENS; k++) {
    if (!(mask >> k & 1)) continue;
    read_until(b, k);
    if (i->function == S_ALLWR) is_done(b, k);
    else was_read(b, k);
  }
}

// ---------------------------------------------------------- one after the other

/** Every other byte of from..to, beginning with the first: nothing that's as long is written in parts smaller than that. */
static u64 every_other(u32 from, u32 to, u32 row) { return bytes_in(from, to, row) & 0x5555555555555555ull << (from & 1); }
static bool range_early(struct board *b, u32 from, u32 to, bool written, const char *who, u32 n) {
  bool early = false;
  for (u32 row = from / GRF_BYTES; row * GRF_BYTES < to && !early; row++)
    early = written ? in_use(b, NO_PIPE, row, every_other(from, to, row)) : to_come(b, NO_PIPE, row, every_other(from, to, row));
  if (!early) return false;
  early = false;
  for (u32 at = from; at < to && !early; at += 2) early = written ? written_early(b, at, NO_PIPE) : read_early(b, at, NO_PIPE, who, n);
  return early;
}
static u32 least(u32 a, u32 b) { return a < b ? a : b; }

static const char *message(struct board *b, const struct inst *i, const struct sent *m, bool early) {
  // (For a0, where its descriptors may be, brw waits; jay never does, and Intel's compiler not always.)
  for (u32 k = 0; k < 2 && !early; k++) early = range_early(b, m->from[k], m->from[k] + m->used[k], false, "its payload %u", k);
  // (So what the ones before it are made of has been read before this one's answer comes.)
  for (u32 left = b->reading; left != 0; left &= left - 1) {
    struct holder *const k = &b->tokens[__builtin_ctz(left)];
    for (u32 n = 0; n < 2 && k->sfid == m->sfid; n++)
      if (k->from[n][0] < m->to + m->to_bytes && m->to < k->from[n][1]) memset(k->from[n], 0, sizeof k->from[n]);
  }
  if (!early) early = range_early(b, m->to, m->to + m->to_bytes, true, NULL, 0);
  begin_answer(b, m->to, m->to + m->to_bytes);
  if (i->wait.mode == T_SET && i->wait.token < TOKENS) {
    b->tokens[i->wait.token] = (struct holder){.sfid = m->sfid,
                                               .order = ++b->messages,
                                               .to = {m->to, m->to + m->to_bytes},
                                               .from = {{m->from[0], m->from[0] + m->bytes[0]}, {m->from[1], m->from[1] + m->bytes[1]}}};
    begin_token(b, i->wait.token);
  } else if (!i->ends && !early) {
    snprintf(b->words, sizeof b->words, "a message needs a token ($0 to $15), so that what comes of it can be waited for");
    early = true;
  }
  return early ? b->words : NULL;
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
  for (u32 k = 0; k < 4 && !early; k++)
    early = range_early(b, begins[k], least(begins[k] + bytes[k], ARF0), k == 3, "source %u", k < 3 ? WHICH[k] : 0);
  begin_answer(b, begins[3], least(begins[3] + bytes[3], ARF0));
  if (i->wait.mode == T_SET && i->wait.token < TOKENS) {
    struct holder *const t = &b->tokens[i->wait.token];
    t->to[0] = begins[3];
    t->to[1] = begins[3] + bytes[3];
    for (u32 k = 0; k < 3; k++) {
      t->from[k][0] = begins[k];
      t->from[k][1] = begins[k] + bytes[k];
    }
    begin_token(b, i->wait.token);
  } else if (!early) {
    snprintf(b->words, sizeof b->words, "dpas needs a token ($0 to $15), so that what comes of it can be waited for");
    early = true;
  }
  return early ? b->words : NULL;
}

/** Arithmetic that reads or writes too early: what of it does first, in words. */
static bool arithmetic_early(struct board *b, const struct thread *t, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  const struct facts *const f = s->facts;
  u16 at[256];
  bool early = false;
  for (u32 k = 0; k < i->sources && !early; k++) {
    if (i->src[k].indirect)
      for (u32 n = 0; n < 2 && !early; n++)
        early = read_early(b, ARF0 + ADDRESS + (i->src[k].sub & 15u) * 2 + n, f->pipe, "the address of source %u", k);
    const u32 many = eu_bytes(t, i, &i->src[k], true, mask, at);
    for (u32 n = 0; n < many && !early; n++) early = read_early(b, at[n], f->pipe, "source %u", k);
  }
  if (f->sums && !early) early = read_early(b, ARF0 + ACC, f->pipe, "the accumulator", 0);
  const u32 many = eu_bytes(t, i, &i->dst, false, mask, at);
  for (u32 n = 0; n < many && !early; n++) early = written_early(b, at[n], f->pipe);
  for (u32 n = 0; n < GRF_BYTES && f->writes_flags && !early; n++)
    early = (f->flags.bytes >> n & 1) && written_early(b, f->flags.row * GRF_BYTES + n, f->pipe);
  return early;
}
/** Something's there: whether it's of the same bytes, too. */
static bool really_early(struct board *b, const struct step *s, const struct begun *e) {
  const struct facts *const f = s->facts;
  const struct piece *const reads = e->p + e->writes;
  bool early = f->sums && to_come(b, f->pipe, (ARF0 + ACC) / GRF_BYTES, 1);
  for (u32 n = 0; n < e->writes && !early; n++) early = in_use(b, f->pipe, e->p[n].row, e->p[n].bytes);
  for (u32 n = 0; n < e->src && !early; n++) early = to_come(b, f->pipe, reads[n].row, reads[n].bytes);
  for (u32 k = 0; k < s->i.sources && !early; k++) early = s->i.src[k].indirect && to_come(b, f->pipe, f->address[k].row, f->address[k].bytes);
  return early;
}

const char *eu_board_step(struct board *b, const struct thread *t, const struct step *s, u32 mask, const struct sent *m) {
  const struct inst *const i = &s->i;
  const struct facts *const f = s->facts;
  if (i->wait.distance != 0 || i->wait.mode != T_NONE || i->op == OP_SYNC) waited(b, s);
  if (i->op == OP_SYNC || i->form == FORM_NOP) return NULL;
  bool early = false;
  if (i->wait.mode != T_NONE && i->wait.token >= (t->grfs > 128 ? 32 : 16)) {
    snprintf(b->words, sizeof b->words, "there are 16 tokens, with 128 registers, and it names $%u", i->wait.token);
    early = true;
  }
  if (m != NULL) return message(b, i, m, early);
  if (i->form == FORM_DPAS) return systolic(b, i);
  if (i->form == FORM_BRANCH) {
    struct begun *const e = eu_board_next(b, f);
    e->writes = 0;
    e->reads = f->reads_flags;
    e->p[0] = f->flags;
    if (f->reads_flags) b->rows[f->flags.row].read |= BIT64(e - b->last);
    begun(b, f->pipe);
    // (After an if or a loop jay takes what's inside for done, whether anybody jumped there or not.)
    if (i->op == OP_ENDIF || i->op == OP_WHILE) eu_board_jumped(b);
    return early ? b->words : NULL;
  }

  // Its bit goes to each register it touches. Whether anything's there at all that isn't done is seen by that; most often nothing is.
  const struct begun *const e = &b->last[place_in(f->pipe, b->begun[f->pipe] + 1)];
  const u64 bit = BIT64(e - b->last), active = b->active, others = active & ~all_of(f->pipe);
  const u32 writing = b->writing, reading = b->reading;
  u64 some = f->sums || f->unsure;
  const struct piece *p = e->p;
  for (const struct piece *const end = p + e->writes; p != end; p++) {
    struct row *const r = &b->rows[p->row];
    some |= ((r->wrote | r->read) & others) | (r->to & writing) | (r->from & reading);
    r->wrote = (r->wrote & active) | bit;
  }
  // (Of flags it reads, and accumulators, less is asked than of sources: they come after those.)
  for (u32 n = 0; n < e->reads; n++, p++) {
    struct row *const r = &b->rows[p->row];
    if (n < e->src) some |= (r->wrote & active) | (r->to & writing);
    r->read = (r->read & active) | bit;
  }
  // (Its bit isn't in `active` yet, so it doesn't meet itself.)
  if (some != 0) {
    if (!early && really_early(b, s, e)) early = arithmetic_early(b, t, s, mask);
    for (u32 n = 0; n < e->writes; n++) written_over(b, others, e->p[n].row, e->p[n].bytes);
  }
  begun(b, f->pipe);
  return early ? b->words : NULL;
}
