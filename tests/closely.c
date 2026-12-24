// Threads that are looked at closely: what's found out by src/eu_closely.c and
// src/eu_waits.c against the simplest way there is (closely_simple.h). For
// each instruction the same has to be said by both, in the same words, and
// afterwards the same registers have to count as written.
//
//   closely           instructions made at random, one after the other
//   closely N         so many programs of them (CLOSELY_SEED=N: others)
//
// All of an execution unit asks for these things by a few functions, which are
// here in the place of src/eu_closely.c's: they ask both ways. So this file is
// linked with other tests, too, whose shaders are looked at both ways then
// (closely-eu, closely-render_replay: see the Makefile and closely.test.sh).
#include "../src/eu.h"

#define closely_new quick_new
#define closely_begin quick_begin
#define closely_before quick_before
#define closely_waits quick_waits
#define closely_after quick_after
#define closely_unsent quick_unsent
#define closely_jumped quick_jumped
#define eu_say heard
#include "closely_simple.h"
#include "../src/eu_closely.c"
#undef closely_new
#undef closely_begin
#undef closely_before
#undef closely_waits
#undef closely_after
#undef closely_unsent
#undef closely_jumped
#undef eu_say
#include <stdatomic.h>

/** What was said of one instruction by one of the two. */
struct saying {
  u32 n;
  struct {
    enum kind kind;
    char words[256];
  } all[8];
};
static _Thread_local struct saying *hears;
static void heard(struct card *c, struct thread *t, struct step *s, enum kind kind, const char *fmt, ...) {
  if (hears->n == COUNT(hears->all)) return;
  va_list args;
  va_start(args, fmt);
  vsnprintf(hears->all[hears->n].words, sizeof hears->all[0].words, fmt, args);
  va_end(args);
  hears->all[hears->n++].kind = kind;
}

/** What eu.c has of both. */
struct both {
  struct closely *quick;
  struct simple simple;
};
static _Atomic u64 looked, wrong, others;
/** Instructions made at random are only compared: nobody's told. */
static bool alone;

/** What's said is then said, if it's the same. */
static void compare(const struct saying *quick, const struct saying *simple, struct card *c, struct thread *t, struct step *s) {
  looked++;
  bool same = quick->n == simple->n;
  for (u32 k = 0; k < simple->n && same; k++)
    same = quick->all[k].kind == simple->all[k].kind && strcmp(quick->all[k].words, simple->all[k].words) == 0;
  wrong += simple->n != 0;
  if (!same && others++ < 10) {
    char text[200];
    eu_text(&s->i, text, sizeof text);
    printf("closely: of %s it's said:\n", text);
    for (u32 k = 0; k < quick->n; k++) printf("    %s\n", quick->all[k].words);
    printf("  and that isn't what the simplest way says:\n");
    for (u32 k = 0; k < simple->n; k++) printf("    %s\n", simple->all[k].words);
  }
  for (u32 k = 0; k < simple->n && !alone; k++) eu_say(c, t, s, simple->all[k].kind, "%s", simple->all[k].words);
}
static void compare_registers(const u64 *quick, const u64 *simple, const char *what, const struct step *s) {
  for (u32 n = 0; n < REGISTERS; n++) {
    if (quick[n] == simple[n]) continue;
    char text[200] = "a message that wasn't sent";
    if (s != NULL) eu_text(&s->i, text, sizeof text);
    if (others++ < 10)
      printf("closely: after %s, of register %u bytes %016llx count as %s, not %016llx\n", text, n, (unsigned long long)quick[n], what,
             (unsigned long long)simple[n]);
    return;
  }
}

struct closely *closely_new(void) {
  struct both *const b = calloc(1, sizeof *b);
  if (b == NULL) bug("no memory");
  b->quick = quick_new();
  b->simple.board = simple_new();
  return (struct closely *)(void *)b;
}
static struct both *both(struct closely *l) { return (struct both *)(void *)l; }
void closely_begin(struct closely *l, const struct thread *t) {
  quick_begin(both(l)->quick, t);
  simple_clear(both(l)->simple.board);
  memset(both(l)->simple.meant, t->ran == 0 ? 0 : 0xff, sizeof both(l)->simple.meant);
}
void closely_before(struct closely *l, struct card *c, struct thread *t, struct step *s, const struct step *before, u32 mask, u32 active) {
  struct saying quick, simple;
  quick.n = simple.n = 0;
  hears = &quick;
  quick_before(both(l)->quick, c, t, s, before, mask, active);
  hears = &simple;
  struct simple *const r = &both(l)->simple;
  r->c = c, r->t = t, r->active = active;
  const char *const why = before == NULL ? NULL : eu_quarrel(&before->i, &s->i);
  if (why != NULL) heard(c, t, s, WRONG, "%s", why);
  simple_look_at_flag(r, s);
  const struct inst *const i = &s->i;
  if (i->form != FORM_SEND && i->form != FORM_BRANCH && i->form != FORM_NOP && i->form != FORM_DPAS && i->op != OP_SYNC) {
    const char *const early = simple_step(r->board, t, i, mask, NULL);
    if (early != NULL) heard(c, t, s, WRONG, "%s", early);
    simple_look_at_sources(r, s, mask);
  }
  compare(&quick, &simple, c, t, s);
}
void closely_waits(struct closely *l, struct card *c, struct thread *t, struct step *s, u32 mask, const struct sent *m) {
  struct saying quick, simple;
  quick.n = simple.n = 0;
  hears = &quick;
  quick_waits(both(l)->quick, c, t, s, mask, m);
  hears = &simple;
  const char *const early = simple_step(both(l)->simple.board, t, &s->i, mask, m);
  if (early != NULL) heard(c, t, s, WRONG, "%s", early);
  compare(&quick, &simple, c, t, s);
}
void closely_after(struct closely *l, struct thread *t, struct step *s, u32 mask) {
  u64 was[REGISTERS], quick[REGISTERS];
  memcpy(was, t->written, sizeof was);
  quick_after(both(l)->quick, t, s, mask);
  memcpy(quick, t->written, sizeof quick);
  memcpy(t->written, was, sizeof was);
  both(l)->simple.t = t;
  simple_look_at_result(&both(l)->simple, s, mask);
  compare_registers(quick, t->written, "written", s);
  compare_registers(both(l)->quick->meant, both(l)->simple.meant, "meant", s);
}
void closely_unsent(struct closely *l, u32 grf, u32 n) {
  quick_unsent(both(l)->quick, grf, n);
  for (u32 k = grf; k < grf + n && k < GRFS; k++) both(l)->simple.meant[k] = ~0ull;
  compare_registers(both(l)->quick->meant, both(l)->simple.meant, "meant", NULL);
}
void closely_jumped(struct closely *l) {
  quick_jumped(both(l)->quick);
  simple_jumped(both(l)->simple.board);
}
/** At the end, whoever's test it is. */
__attribute__((destructor)) static void end(void) {
  printf("closely: %llu instructions were looked at both ways, something's wrong with %llu of them, and %llu times it wasn't the same\n",
         (unsigned long long)looked, (unsigned long long)wrong, (unsigned long long)others);
  fflush(stdout);
  if (others != 0 || looked == 0) _Exit(1);
}

// --------------------------------------------------------- instructions at random

static u64 seed = 1;
static u32 any(u32 below) {
  seed = seed * 6364136223846793005ull + 1442695040888963407ull;
  return (u32)((seed >> 33) % below);
}
static bool one_in(u32 n) { return any(n) == 0; }
/** Registers a program is about: few, so that instructions meet. */
static u32 first_grf, grfs;
/** One in so many instructions doesn't wait as it should; and one in so many operands is an odd one. */
static u32 careless, odd;
static u32 stride_of(u32 most) { return one_in(most + 1) ? 0 : 1u << any(most); }

static void some_operand(struct operand *o, bool source, u32 lanes, bool may_be_number) {
  static const u8 TYPES[] = {F, F, F, F, UD, UD, D, D, HF, UW, W, UB, B, UQ, Q, DF, BF};
  *o = (struct operand){.file = GRF, .type = TYPES[any(COUNT(TYPES))]};
  const u32 size = type_size(o->type);
  o->nr = (u8)(first_grf + any(grfs));
  o->sub = (u8)(one_in(3) ? any(64 / size) * size : 0);
  if (one_in(odd)) o->sub = (u8)any(64);
  if (one_in(odd)) o->nr = (u8)any(256);
  o->hstride = 1;
  if (source) {
    o->vstride = 1, o->width = 1, o->hstride = 0;
    if (one_in(3) || lanes == 1) o->vstride = 0;
    if (one_in(6)) o->vstride = (u8)stride_of(6), o->width = (u8)(1u << any(5)), o->hstride = (u8)stride_of(3);
    o->negate = one_in(8), o->abs = one_in(8);
  } else if (one_in(6)) o->hstride = (u8)stride_of(3);
  if (source && may_be_number && one_in(5)) {
    o->file = IMM;
    o->type = one_in(4) ? (one_in(2) ? VF : UV) : o->type;
    return;
  }
  if (one_in(8)) {
    static const u8 KINDS[] = {A_NULL, A_NULL, A_ADDRESS, A_ADDRESS, A_ACC, A_ACC, A_ACC, A_FLAG, A_FLAG, A_MASK, A_STATE, A_CONTROL, A_TIME, 13};
    o->file = ARF;
    o->nr = (u8)(KINDS[any(COUNT(KINDS))] << 4 | (one_in(3) ? any(4) : 0));
    if (one_in(2)) o->sub &= 15;
  } else if (one_in(12)) {
    o->indirect = true;
    o->sub = (u8)any(16);
    o->add = (int16_t)(one_in(3) ? any(256) - 128 : 0);
    if (source && one_in(2)) o->vstride = VXH, o->width = (u8)(1u << any(4));
  }
}
static struct wait some_wait(const struct inst *i, u32 tokens) {
  struct wait w = {0};
  if (!one_in(careless)) w.distance = 1, w.pipe = ALL_PIPES;
  else if (one_in(2)) w.distance = (u8)any(8), w.pipe = (u8)any(PIPES + 1);
  if (one_in(3)) w.mode = (u8)(1 + any(3)), w.token = (u8)any(one_in(20) ? 32 : tokens);
  if ((i->form == FORM_SEND || i->form == FORM_DPAS) && !one_in(8)) w.mode = T_SET, w.token = (u8)any(tokens);
  return w;
}
static void some_instruction(struct inst *i, u32 tokens) {
  static const u8 OPS[] = {OP_MOV,  OP_MOV,  OP_MOV,  OP_MOV, OP_ADD,  OP_ADD,  OP_MUL,  OP_MUL, OP_MAD, OP_MAD,   OP_SEL,   OP_SEL, OP_SEL,
                           OP_CMP,  OP_CMP,  OP_XOR,  OP_AND, OP_MATH, OP_MATH, OP_MAC,  OP_MACH, OP_MACL, OP_ADDC, OP_SUBB, OP_CSEL, OP_MOVI,
                           OP_ADD3, OP_BFN,  OP_SEND, OP_SEND, OP_SEND, OP_SEND, OP_DPAS, OP_SYNC, OP_SYNC, OP_NOP, OP_IF, OP_ENDIF, OP_WHILE,
                           OP_BREAK, OP_JMPI};
  *i = (struct inst){.op = OPS[any(COUNT(OPS))], .bytes = 16};
  u32 sources;
  i->form = (u8)eu_form(i->op, &sources);
  i->sources = (u8)sources;
  i->lanes = (u8)(one_in(3) ? 1u << any(6) : one_in(3) ? 1 : one_in(2) ? 32 : 16);
  if (one_in(6)) i->first = (u8)(any(4) * 8);
  if (i->first + i->lanes > LANES) i->first = 0;
  i->no_mask = one_in(4);
  i->flag = (u8)any(8);
  i->saturate = one_in(12);
  if (one_in(4) || (i->op == OP_SEL && one_in(2))) i->predicate = (u8)(1 + any(3)), i->inverse = one_in(2);
  if (i->op == OP_CMP || i->op == OP_CSEL || one_in(8)) i->cond = (u8)(1 + any(6));
  if (i->op == OP_MATH) i->cond = C_NONE, i->function = (u8)(one_in(3) ? M_INVM + any(2) : M_INV);
  if (i->op == OP_SYNC) {
    static const u8 SYNCS[] = {S_NOP, S_NOP, S_ALLRD, S_ALLWR, S_BAR};
    i->cond = C_NONE, i->function = SYNCS[any(COUNT(SYNCS))];
    if (one_in(2)) i->src[0] = (struct operand){.file = IMM, .type = UD, .imm = any(0x10000)};
    i->wait = some_wait(i, tokens);
    return;
  }
  for (u32 k = 0; k < i->sources && k < 3; k++) some_operand(&i->src[k], true, i->lanes, k != 2);
  some_operand(&i->dst, false, i->lanes, false);
  // (What a mov, or a sel, moves is mostly as it is. And an operand may be there twice.)
  if ((i->op == OP_MOV || i->op == OP_SEL) && !one_in(4))
    for (u32 k = 0; k < i->sources; k++) i->src[k].type = i->dst.type, i->src[k].negate = i->src[k].abs = false;
  if (i->sources > 1 && one_in(6)) i->src[1] = i->src[0];
  if (i->form == FORM_DPAS) {
    i->depth = 8, i->repeat = (u8)(1 + any(8));
    for (u32 k = 0; k < 3; k++) i->src[k].file = GRF, i->src[k].indirect = false, i->src[k].nr %= 200;
    i->dst.file = GRF, i->dst.indirect = false, i->dst.nr %= 200;
    if (one_in(3)) i->src[0].file = ARF, i->src[0].nr = 0;
    if (one_in(3)) i->src[2].sub = (u8)any(64);
  }
  if (i->form == FORM_SEND) i->ends = one_in(16);
  i->wait = some_wait(i, tokens);
}
/** What eu.c's send() says of one. */
static struct sent some_message(u32 most) {
  static const u8 UNITS[] = {TO_UGM, TO_UGM, TO_SLM, TO_SAMPLER, TO_RENDER, TO_GATEWAY, TO_NULL};
  struct sent m = {.sfid = UNITS[any(COUNT(UNITS))]};
  for (u32 k = 0; k < 2; k++) {
    const u32 many = k == 1 && one_in(2) ? 0 : 1 + any(4), grf = first_grf + any(grfs);
    if (many == 0 || grf + many > most) continue;
    m.from[k] = grf * 64, m.bytes[k] = many * 64;
    m.used[k] = one_in(4) ? 0 : one_in(3) ? 4u << any(5) : many * 64;
    if (m.used[k] > m.bytes[k]) m.used[k] = m.bytes[k];
  }
  const u32 back = one_in(3) ? 0 : 1 + any(5), grf = first_grf + any(grfs);
  if (back != 0 && grf + back <= most) m.to = grf * 64, m.to_bytes = back * 64;
  return m;
}
enum { LONG = 32 };
static void program(struct closely *l) {
  static struct thread t;
  static struct step steps[LONG];
  memset(steps, 0, sizeof steps);
  const u32 many = 4 + any(LONG - 4), tokens = one_in(2) ? 3 : 16;
  grfs = 2 + any(one_in(3) ? 60 : 12);
  t.grfs = one_in(3) ? 256 : 128;
  first_grf = one_in(4) ? t.grfs - grfs : any(t.grfs - grfs);
  careless = one_in(3) ? 1 : 2 + any(20);
  odd = one_in(3) ? 4 : 60;
  for (u32 n = 0; n < many; n++) {
    some_instruction(&steps[n].i, tokens);
    steps[n].all = steps[n].i.lanes == 32 ? ONES : BIT(steps[n].i.lanes) - 1;
  }
  // The same instructions several times over, as they are kept: with other lanes, and other addresses.
  const u32 empty = any(5);
  for (u32 turn = 0; turn < 6; turn++) {
    t.ran = one_in(4);
    if (turn == 0 || !one_in(3)) closely_begin(l, &t);
    for (u32 k = 0; k < REGISTERS; k++) t.written[k] = one_in(1 + empty) ? (u64)any(ONES) << 32 | any(ONES) : ~0ull;
    if (one_in(4)) memset(t.written, 0, sizeof t.written);
    for (u32 k = 0; k < 16; k++) {
      const u16 a = (u16)(one_in(8) ? any(0x10000) : (first_grf + any(grfs)) * 64 + any(16) * 4);
      memcpy(t.arf + ADDRESS + 2 * k, &a, 2);
    }
    const u32 active = one_in(3) ? any(ONES) : ONES;
    const struct step *before = NULL;
    for (u32 n = 0; n < many; n++) {
      struct step *const s = &steps[n];
      const struct inst *const i = &s->i;
      for (u32 k = 0; k < 4; k++) {
        const u32 flags = any(ONES);
        memcpy(t.arf + FLAGS + 4 * k, &flags, 4);
      }
      u32 mask = i->no_mask ? s->all : active >> i->first & s->all;
      if (i->predicate != P_NONE && i->op != OP_SEL) mask &= eu_predicated(&t, s);
      closely_before(l, NULL, &t, s, before, mask, one_in(20) ? 0 : active);
      before = one_in(12) ? NULL : one_in(12) ? &steps[any(n + 1)] : s;
      if (i->form == FORM_SEND) {
        if (mask == 0 && !i->ends) {
          closely_unsent(l, i->dst.nr, any(32));
          continue;
        }
        const struct sent m = some_message(t.grfs);
        closely_waits(l, NULL, &t, s, mask, &m);
      } else if (i->form == FORM_BRANCH || i->form == FORM_DPAS || i->op == OP_SYNC) closely_waits(l, NULL, &t, s, mask, NULL);
      else if (i->form != FORM_NOP) closely_after(l, &t, s, mask);
      if (one_in(30)) closely_jumped(l);
    }
  }
}

/** (Where this is linked with another test, that one's is taken.) */
__attribute__((weak)) int main(int n, char **args) {
  alone = true;
  if (getenv("CLOSELY_SEED") != NULL) seed = (u64)atol(getenv("CLOSELY_SEED")) * 2 + 1;
  struct closely *const l = closely_new();
  // (What's kept of an instruction is never given back here.)
  const u32 many = n > 1 ? (u32)atol(args[1]) : 4000;
  for (u32 k = 0; k < many; k++) program(l);
  return 0;
}
