// Programs of the execution units as x86-64 code, for threads that nobody
// looks at closely: what eu.c's loop does, and has to come to the same, down
// to how many instructions it was and where each lane waits.
//
// What's translated is all of a program that ran before: each host's thread
// does so for itself, once the program has run for a while, so nothing here is
// shared. Code that never ran isn't, and is left to eu.c, as are calls and the
// last message. If that costs too much later, the program's translated again.
//
// Each block of it is there twice: for all lanes of the thread, and for some
// of them, whose others wait at places that are known: ends of ifs and loops.
// A mask for each place says who waits there. Where one begins, those who wait
// there join; if that makes all of them, it goes on in the code for all.
#include "eu_jit.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef __x86_64__

enum {
  BUFFER = 64 << 20,
  CONSTANTS = 1 << 15,
  /** Room that a program needs at most: it's looked for before one is begun. */
  EACH = 4096,
  /** How far from its first instruction a program may reach, in 8 bytes. */
  SPAN = 1 << 15,
  MOST_BLOCKS = PLACES,
  /** Instructions of a block. */
  LONGEST = 96,
  JUMPS = 6 * PLACES,
};
_Static_assert(COUNT(((struct jit *)NULL)->hash) >= 2 * CONSTANTS, "a table of constants that may be full");

/** A place where lanes may go on, or wait. */
struct place {
  u32 ip;
  /** Its instructions; 0: it isn't translated. */
  u16 n;
  /** Lanes may wait here, and those that left the loop which ends here (they go on at `after`); and code may come from elsewhere. */
  bool joins, left, entered;
  u16 after;
  struct step *s;
  /** For all lanes, and for some; and for all, where some come from who have counted already. */
  u8 *code[3];
};
enum { ALL, SOME, ALL_COUNTED };
struct landing {
  struct program *program;
  u32 ip, n;
  const u8 *code[2];
};
struct program {
  u64 instructions, looked;
  u32 cr0;
  /** Lanes that its instructions are for, in all. */
  u32 need;
  u32 places_n;
  struct place *places;
  u32 pages_n;
  struct code_page *pages[SPAN / 512 + 2];
};

enum { SEEN = 1, BEGINS = 2, JOINS = 4, LEFT = 8, ENTERED = 16 };
struct building {
  struct step *at[SPAN];
  u8 marks[SPAN];
  u16 number[SPAN];
  u32 todo[SPAN];
  struct place places[PLACES];
  u32 places_n;
  struct plan plans[LONGEST];
  struct {
    u8 *from;
    u16 to;
    u8 which;
  } jumps[JUMPS];
  u32 jumps_n;
  /** What's behind the code: ways that are seldom gone. */
  struct seldom {
    enum { SPENT, LEFT_THERE, STUCK_THERE, PARTED, NOT_ALL } what;
    u8 *from;
    u32 ip, undone;
    u16 place;
  } seldom[JUMPS];
  u32 seldoms;
  u32 root;
};

// ------------------------------------------------------------ in, and out

struct rm constant(struct jit *j, const void *bytes) {
  u64 w[4];
  memcpy(w, bytes, 32);
  u64 h = (w[0] ^ w[1] * 3 ^ w[2] * 5 ^ w[3] * 7) * 0x9e3779b97f4a7c15ull;
  for (u32 n = (u32)(h >> 48);; n = (n + 1) % COUNT(j->hash)) {
    if (j->hash[n] == 0) {
      // (Full: eu_jit_build() sees to it that this doesn't happen.)
      if (j->constants == CONSTANTS) bug("no room for constants");
      memcpy(j->buffer + j->constants * 32, w, 32);
      j->hash[n] = (u16)++j->constants;
    }
    const u32 at = (j->hash[n] - 1u) * 32;
    if (memcmp(j->buffer + at, w, 32) == 0) return (struct rm){IN_CONST, at};
  }
}
struct rm constant32(struct jit *j, u32 v) {
  const u32 all[8] = {v, v, v, v, v, v, v, v};
  return constant(j, all);
}
static void ways(struct jit *j) {
  static const u8 SAVED[5] = {RBX, RBP, R12, R13, R14};
  j->enter = (void (*)(struct thread *, struct going *, const u8 *))j->at;
  for (int i = 0; i < 5; i++) {
    if (SAVED[i] > 7) b1(j, 0x41);
    b1(j, 0x50 | (SAVED[i] & 7));
  }
  gm(j, 1, MOV, RBX, host(RDI), 0);
  gm(j, 1, MOV, R14, host(RSI), 0);
  gr(j, MOV, ACTIVE, G(active));
  gr(j, MOV, BUDGET, G(budget));
  gr(j, 0xff, 4, host(RDX));
  j->leave = j->at;
  gr(j, MOV_TO, ACTIVE, G(active));
  gr(j, MOV_TO, BUDGET, G(budget));
  for (int i = 4; i >= 0; i--) {
    if (SAVED[i] > 7) b1(j, 0x41);
    b1(j, 0x58 | (SAVED[i] & 7));
  }
  b1(j, 0xc5), b1(j, 0xf8), b1(j, 0x77);
  b1(j, 0xc3);
}

struct jit *eu_jit_new(void) {
  if (!__builtin_cpu_supports("x86-64-v3")) return NULL;
  u8 *const buffer = mmap(NULL, BUFFER, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  // (Some systems let nobody have memory that can be written and run: then nothing's translated.)
  if (buffer == MAP_FAILED) return NULL;
  struct jit *const j = calloc(1, sizeof *j);
  if (j == NULL) bug("no memory");
  j->buffer = buffer;
  j->at = buffer + CONSTANTS * 32;
  ways(j);
  j->first = j->at;
  return j;
}
void eu_jit_forget(struct jit *j) {
  j->at = j->first;
  j->constants = 0;
  memset(j->hash, 0, sizeof j->hash);
}

// ---------------------------------------------------------------- one program

static struct place *place_at(struct building *b, u32 ip) { return &b->places[b->number[(ip - b->root) / 8]]; }
static bool within(const struct building *b, u32 ip) { return ip % 8 == b->root % 8 && ip - b->root < (SPAN - 2) * 8; }

/** Whether a jump is one of those that are translated: both its ends are known. */
static bool jumps(const struct building *b, const struct step *s, u32 ip) {
  const struct inst *const i = &s->i;
  if (i->src[0].file != IMM) return false;
  const u32 jip = ip + (u32)i->jip, uip = ip + (u32)i->uip, next = ip + i->bytes;
  if (!within(b, jip)) return false;
  switch (i->op) {
  case OP_JMPI:
  case OP_WHILE:
  case OP_ENDIF:
  case OP_JOIN:
  case OP_IF:
  case OP_BRD: return true;
  case OP_BREAK: {
    if (!within(b, uip)) return false;
    // Whether they go on behind it depends on what's there.
    const struct step *const end = b->at[(uip - b->root) / 8];
    return end != NULL && !(uip == next && jip != next);
  }
  case OP_ELSE:
  case OP_CONT:
  case OP_HALT:
  case OP_GOTO:
  case OP_BRC: return within(b, uip);
  }
  return false;
}
/** One that isn't translated: eu.c does it, and what's after it. */
static bool stops(const struct building *b, const struct step *s, u32 ip) {
  return s->i.form == FORM_BRANCH && !jumps(b, s, ip);
}
static bool ends(const struct step *s) { return s->i.form == FORM_SEND && s->i.ends; }
/** It says how floats are reckoned with from here on. */
static bool changes(const struct step *s) { return s->special && s->i.dst.file == ARF && !s->i.dst.indirect && s->i.dst.nr >> 4 == A_CONTROL; }

static void mark(struct building *b, u32 ip, u32 how) { b->marks[(ip - b->root) / 8] |= (u8)how; }
/** All that's known of the program: how many instructions that is. */
static u32 look_for_code(struct building *b, struct card *c, struct thread *t, struct program *p) {
  u32 many = 0, n = 0, last_page = ONES;
  memset(b->at, 0, sizeof b->at);
  memset(b->marks, 0, sizeof b->marks);
  b->todo[n++] = b->root;
  mark(b, b->root, BEGINS | ENTERED);
  while (n > 0) {
    u32 ip = b->todo[--n];
    for (;;) {
      if (!within(b, ip)) break;
      const u32 slot = (ip - b->root) / 8;
      if (b->marks[slot] & SEEN) break;
      struct code_page *page[2];
      struct step *const s = eu_known(c, t, ip, page);
      if (s == NULL) break;
      b->marks[slot] |= SEEN;
      b->at[slot] = s;
      many++;
      if (slot / 512 != last_page || page[1] != NULL)
        for (u32 k = 0; k < 2 && page[k] != NULL; k++) {
          u32 there = 0;
          while (there < p->pages_n && p->pages[there] != page[k]) there++;
          if (there == p->pages_n && there < COUNT(p->pages)) p->pages[p->pages_n++] = page[k];
        }
      last_page = slot / 512;
      const struct inst *const i = &s->i;
      if (ends(s) || changes(s)) break;
      if (i->form == FORM_BRANCH) {
        const u32 ends[2] = {ip + (u32)i->jip, ip + (u32)i->uip};
        for (u32 k = 0; k < 2 && i->src[0].file == IMM && i->op != OP_RET && i->op != OP_CALLA; k++)
          if (within(b, ends[k]) && n + 2 < SPAN && !(b->marks[(ends[k] - b->root) / 8] & SEEN)) b->todo[n++] = ends[k];
        if (i->op == OP_RET) break;
      }
      ip += i->bytes;
    }
  }
  return many;
}
/** Where blocks begin, and lanes may wait. false: there are too many. */
static bool look_for_places(struct building *b, struct program *p) {
  p->need = 0;
  for (u32 slot = 0; slot < SPAN; slot++) {
    const struct step *const s = b->at[slot];
    if (s == NULL) continue;
    const struct inst *const i = &s->i;
    const u32 ip = b->root + slot * 8, next = ip + i->bytes, jip = ip + (u32)i->jip, uip = ip + (u32)i->uip;
    if (!i->no_mask && i->form != FORM_NOP && i->op != OP_SYNC && i->op != OP_JMPI) p->need |= (i->lanes == 32 ? ONES : BIT(i->lanes) - 1) << i->first;
    if (stops(b, s, ip) || changes(s)) {
      // eu.c goes on from there, and may leave lanes that wait.
      const u32 ends[3] = {next, jip, uip};
      for (u32 k = 0; k < (i->form == FORM_BRANCH && i->src[0].file == IMM && i->op != OP_CALLA ? 3 : 1); k++)
        if (within(b, ends[k])) mark(b, ends[k], BEGINS | JOINS | ENTERED);
      continue;
    }
    if (i->form != FORM_BRANCH || ends(s)) continue;
    mark(b, next, BEGINS);
    mark(b, jip, BEGINS | ENTERED);
    switch (i->op) {
    case OP_IF:
    case OP_BRD: mark(b, jip, JOINS); break;
    case OP_WHILE: mark(b, next, JOINS | ENTERED); break;
    case OP_BREAK: {
      const struct step *const end = b->at[(uip - b->root) / 8];
      if (end->i.op != OP_WHILE) mark(b, uip, BEGINS | JOINS | ENTERED);
      else {
        mark(b, uip, BEGINS | LEFT | ENTERED);
        mark(b, uip + end->i.bytes, BEGINS | JOINS | ENTERED);
      }
      break;
    }
    case OP_ELSE:
    case OP_CONT:
    case OP_HALT:
    case OP_GOTO:
    case OP_BRC:
      mark(b, uip, BEGINS | JOINS | ENTERED);
      if (i->op == OP_GOTO && i->branch_control) mark(b, next, JOINS | ENTERED);
      break;
    }
  }
  // A jump into the middle of an instruction: nobody writes that, and blocks count on each going on where the next begins.
  for (u32 slot = 0; slot + 1 < SPAN; slot++)
    if (b->at[slot] != NULL && b->at[slot]->i.bytes == 16 && (b->at[slot + 1] != NULL || b->marks[slot + 1] != 0)) return false;
  // (Lanes that wait are only met where a block begins; and what's long is cut, so that it needn't have much left to do.)
  b->places_n = 0;
  for (u32 slot = 0, since = 0; slot < SPAN; slot++) {
    if (b->at[slot] == NULL && !(b->marks[slot] & BEGINS)) continue;
    if (!(b->marks[slot] & BEGINS) && since < LONGEST) {
      since++;
      continue;
    }
    since = 1;
    if (b->places_n == PLACES) return false;
    b->number[slot] = (u16)b->places_n;
    b->marks[slot] |= BEGINS;
    b->places[b->places_n++] = (struct place){.ip = b->root + slot * 8, .joins = b->marks[slot] & JOINS, .left = b->marks[slot] & LEFT,
                                              .entered = b->marks[slot] & ENTERED, .s = b->at[slot]};
  }
  for (u32 n = 0; n < b->places_n; n++) {
    struct place *const at = &b->places[n];
    if (at->left) at->after = b->number[(at->ip + at->s->i.bytes - b->root) / 8];
  }
  return true;
}

// --------------------------------------------------------------------- flow

static void to_code(struct jit *j, u8 *from, const struct place *p, u32 which) {
  struct building *const b = j->building;
  b->jumps[b->jumps_n].from = from;
  b->jumps[b->jumps_n].to = (u16)(p - b->places);
  b->jumps[b->jumps_n++].which = (u8)which;
}
static void to(struct jit *j, u8 *from, const struct place *p, bool some) { to_code(j, from, p, some ? SOME : ALL); }
static void seldom(struct jit *j, u8 *from, int what, u32 ip, u32 undone, const struct place *p) {
  struct building *const b = j->building;
  b->seldom[b->seldoms++] = (struct seldom){.what = what, .from = from, .ip = ip, .undone = undone, .place = (u16)(p - b->places)};
}
static size_t waits_at(const struct building *b, const struct place *p, bool left) {
  return (left ? offsetof(struct going, gone) : offsetof(struct going, waits)) + 4 * (size_t)(p - b->places);
}
/** Lanes in r wait there. */
static void wait_at(struct jit *j, u32 r, const struct place *p, bool left) { gr(j, OR_TO, r, going_at((u32)waits_at(j->building, p, left))); }

/** Says so: a jump goes over places from `from` on, by their numbers, and lanes wait there. */
static void passes_by(struct going *g, struct thread *t, struct step *s, u32 from, u32 past) {
  u32 all = 0;
  for (u32 n = from; n < past; n++) all |= g->waits[n] | g->gone[n];
  if (all == 0) return;
  const u32 lane = (u32)__builtin_ctz(all);
  for (u32 n = from; n < past; n++)
    if ((g->waits[n] | g->gone[n]) >> lane & 1) eu_passes_by(g->card, t, s, g->program->places[n].ip, lane);
}
/** The thread goes on at `far`. Who waits before that, from a place on, never runs again, which is a mistake that's told. */
static void go_over(struct jit *j, struct step *s, u32 ip, const struct place *from, const struct place *far) {
  struct building *const b = j->building;
  // (Only a few are looked at here: a program may have thousands, and as many jumps over all of them.)
  enum { FEW_PLACES = 16 };
  u32 many = 0;
  for (const struct place *p = from; p < far && many <= FEW_PLACES; p++) many += p->left + p->joins;
  if (many != 0) {
    u8 *none = NULL;
    if (many <= FEW_PLACES) {
      bool any = false;
      for (const struct place *p = from; p < far; p++)
        for (u32 left = 0; left < 2; left++)
          if (left ? p->left : p->joins) {
            gr(j, any ? OR : MOV, RAX, going_at((u32)waits_at(b, p, left)));
            any = true;
          }
      gr(j, TEST, RAX, host(RAX));
      none = jcc(j, EQUAL);
    }
    store_constant(j, T(ip), ip);
    gm(j, 1, MOV, RDI, host(R14), 0);
    gm(j, 1, MOV, RSI, host(RBX), 0);
    set64(j, RDX, (u64)s);
    set(j, RCX, (u32)(from - b->places));
    set(j, R8, (u32)(far - b->places));
    call_c(j, (const void *)passes_by);
    if (none != NULL) aim(none, j->at);
  }
  to(j, jmp(j), far, true);
}
/** Nobody goes on at `next`, which is right behind an instruction, unless someone waits there: then it's `far` where the thread goes. */
static void nobody_here(struct jit *j, struct step *s, u32 ip, const struct place *next, const struct place *far) {
  struct building *const b = j->building;
  if (next->joins) {
    gi(j, I_CMP, going_at((u32)waits_at(b, next, false)), 0);
    to(j, jcc(j, NOT_EQUAL), next, true);
  }
  if (next->left) {
    gi(j, I_CMP, going_at((u32)waits_at(b, next, true)), 0);
    to(j, jcc(j, NOT_EQUAL), next, true);
  }
  go_over(j, s, ip, next + 1, far);
}
/** Those of the thread's lanes that take a jump, into eax. */
static void taken(struct jit *j, const struct inst *i) {
  jit_mask(j, i, true);
  shift(j, S_LEFT, RAX, i->first);
  if (i->no_mask) gr(j, AND, RAX, host(ACTIVE));
}
/** A jump, if not all lanes run, or they part here. All registers are in memory. Goes on at one of its ends in any case. */
static void apart(struct jit *j, struct step *s, u32 ip) {
  struct building *const b = j->building;
  const struct inst *const i = &s->i;
  const struct place *const next = place_at(b, ip + i->bytes), *const jip = place_at(b, ip + (u32)i->jip);
  const struct place *const uip = i->op == OP_ELSE || i->op == OP_CONT || i->op == OP_HALT || i->op == OP_GOTO || i->op == OP_BRC || i->op == OP_BREAK
                                      ? place_at(b, ip + (u32)i->uip) : jip;
  if (i->op == OP_JMPI) {
    jit_mask(j, i, true);
    gi(j, I_AND, host(RAX), 1);
    to(j, jcc(j, NOT_EQUAL), jip, true);
    to(j, jmp(j), next, true);
    return;
  }
  switch (i->op) {
  case OP_IF:
    taken(j, i);
    gr(j, XOR, ACTIVE, host(RAX));
    wait_at(j, ACTIVE, jip, false);
    gr(j, MOV, ACTIVE, host(RAX));
    break;
  case OP_ELSE:
    if (uip != jip) {
      // If nobody waits anywhere, and it's for all of them or for none, they go on right there. Else they only wait there, and the thread
      // goes by way of jip.
      taken(j, i);
      gr(j, CMP, ACTIVE, G(total));
      u8 *const others = jcc(j, NOT_EQUAL);
      gr(j, TEST, RAX, host(RAX));
      to(j, jcc(j, EQUAL), uip, true);
      gr(j, CMP, RAX, host(ACTIVE));
      to(j, jcc(j, EQUAL), uip, true);
      aim(others, j->at);
    }
    wait_at(j, ACTIVE, uip, false);
    gr(j, XOR, ACTIVE, host(ACTIVE));
    nobody_here(j, s, ip, next, jip);
    return;
  case OP_WHILE: {
    taken(j, i);
    gr(j, TEST, RAX, host(RAX));
    u8 *const none = jcc(j, EQUAL);
    gr(j, XOR, ACTIVE, host(RAX));
    wait_at(j, ACTIVE, next, false);
    gr(j, MOV, ACTIVE, host(RAX));
    to(j, jmp(j), jip, true);
    aim(none, j->at);
    break;
  }
  case OP_BREAK:
    taken(j, i);
    wait_at(j, RAX, uip, uip->s->i.op == OP_WHILE);
    gr(j, XOR, ACTIVE, host(RAX));
    break;
  case OP_CONT:
  case OP_HALT:
  case OP_GOTO:
  case OP_BRC:
    taken(j, i);
    if (uip != jip) {
      gr(j, CMP, RAX, G(total));
      to(j, jcc(j, EQUAL), uip, true);
    }
    wait_at(j, RAX, uip, false);
    gr(j, XOR, ACTIVE, host(RAX));
    if (i->op == OP_GOTO && i->branch_control) {
      gr(j, TEST, RAX, host(RAX));
      u8 *const none = jcc(j, EQUAL);
      wait_at(j, ACTIVE, next, false);
      gr(j, XOR, ACTIVE, host(ACTIVE));
      go_over(j, s, ip, next, uip);
      aim(none, j->at);
    }
    break;
  case OP_BRD:
    taken(j, i);
    wait_at(j, RAX, jip, false);
    gr(j, XOR, ACTIVE, host(RAX));
    break;
  }
  gr(j, TEST, ACTIVE, host(ACTIVE));
  to(j, jcc(j, NOT_EQUAL), next, true);
  nobody_here(j, s, ip, next, jip);
}
/** A jump, if all lanes run: they go together, most often. Goes on right behind it if it's to go on at `next`. */
static void together(struct jit *j, struct step *s, u32 ip) {
  struct building *const b = j->building;
  const struct inst *const i = &s->i;
  const u32 all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  if (i->op == OP_ENDIF || i->op == OP_JOIN) return;
  const bool far = i->op == OP_ELSE || i->op == OP_CONT || i->op == OP_HALT || i->op == OP_GOTO || i->op == OP_BRC;
  const struct place *const there = place_at(b, ip + (u32)(far ? i->uip : i->jip));
  // (An else has all go to its uip, whatever its predicate says; but if that isn't the same for all, by way of jip.)
  const bool way = i->op != OP_ELSE || i->jip != i->uip;
  if (!way || (i->predicate == P_NONE && i->op != OP_IF && i->op != OP_BREAK)) {
    to(j, jmp(j), there, false);
    return;
  }
  if (i->predicate == P_NONE && i->op == OP_IF) return;
  jit_mask(j, i, true);
  if (i->op == OP_JMPI) {
    gi(j, I_AND, host(RAX), 1);
    to(j, jcc(j, NOT_EQUAL), there, false);
    return;
  }
  if (i->op == OP_BREAK) {
    gr(j, TEST, RAX, host(RAX));
    seldom(j, jcc(j, NOT_EQUAL), PARTED, ip, 0, there);
    return;
  }
  gi(j, I_CMP, host(RAX), all);
  if (i->op == OP_IF) {
    seldom(j, jcc(j, NOT_EQUAL), NOT_ALL, ip, 0, there);
    return;
  }
  to(j, jcc(j, EQUAL), there, false);
  gr(j, TEST, RAX, host(RAX));
  if (i->op == OP_ELSE) to(j, jcc(j, EQUAL), there, false);
  seldom(j, i->op == OP_ELSE ? jmp(j) : jcc(j, NOT_EQUAL), PARTED, ip, 0, there);
}

// ------------------------------------------------------------------- blocks

/** Leaves, to go on at ip. */
static void leave_at(struct jit *j, u32 ip) {
  store_constant(j, T(ip), ip);
  aim(jmp(j), j->leave);
}
/** What C does of an instruction. undone: how many of its block are behind it. */
static void by_c(struct jit *j, const struct plan *p, u32 ip, u32 undone) {
  const struct inst *const i = &p->s->i;
  // (Each block is there twice; and messages are always C's.)
  j->counts.calls += j->all && p->what != P_SEND;
  jit_flush(j, false);
  if (p->what == P_SEND && i->ends && !j->all) {
    // Lanes that wait elsewhere never come here any more: that's eu.c's to say.
    gr(j, CMP, ACTIVE, G(total));
    seldom(j, jcc(j, NOT_EQUAL), LEFT_THERE, ip, undone + 1, j->building->places);
  }
  if (p->what == P_SPECIAL) {
    store_constant(j, T(ip), ip);
    gm(j, 1, MOV, RDI, G(run), 0);
    set64(j, RSI, (u64)p->s);
    gr(j, MOV, RDX, host(ACTIVE));
    call_c(j, (const void *)eu_special);
    gi(j, I_CMP, host(RAX), RUNS);
    seldom(j, jcc(j, NOT_EQUAL), STUCK_THERE, 0, undone, j->building->places);
    return;
  }
  // (sel's flags are its own business.)
  const bool predicated = i->predicate != P_NONE && i->op != OP_SEL, known = !predicated && (i->no_mask || j->all);
  jit_mask(j, i, predicated);
  u8 *skip = NULL;
  if (!known && !(p->what == P_SEND && i->ends)) {
    gr(j, TEST, RAX, host(RAX));
    skip = jcc(j, EQUAL);
  }
  if (p->what == P_SEND) {
    store_constant(j, T(ip), ip);
    gr(j, MOV, RCX, host(RAX));
    gm(j, 1, MOV, RDI, G(card), 0);
    gm(j, 1, MOV, RSI, host(RBX), 0);
    set64(j, RDX, (u64)p->s);
    call_c(j, (const void *)p->s->send);
    b1(j, 0x84), b1(j, 0xc0); // test al, al
    seldom(j, jcc(j, EQUAL), STUCK_THERE, STUCK, undone, j->building->places);
  } else {
    gr(j, MOV, RDX, host(RAX));
    gm(j, 1, MOV, RDI, host(RBX), 0);
    set64(j, RSI, (u64)p->s);
    call_c(j, (const void *)p->s->run);
  }
  if (skip != NULL) aim(skip, j->at);
}
/** held: code goes on into it from the one before, for all lanes, and what that has in registers is right. */
static bool block(struct jit *j, struct place *at, u32 grfs, bool some, bool held) {
  struct building *const b = j->building;
  j->all = !some;
  if (!held) jit_nothing_held(j);
  // What it has.
  u32 n = 0, ip = at->ip;
  struct step *last = NULL;
  bool stopped = false;
  for (;; n++) {
    struct step *const s = b->at[(ip - b->root) / 8];
    stopped = s == NULL || !within(b, ip) || stops(b, s, ip);
    if (stopped || (n > 0 && (b->marks[(ip - b->root) / 8] & BEGINS))) break;
    jit_plan(&b->plans[n], s, grfs);
    ip += s->i.bytes;
    if (s->i.form == FORM_BRANCH || changes(s) || ends(s)) {
      last = s;
      n++;
      break;
    }
  }
  at->n = (u16)n;
  at->code[some ? SOME : ALL] = j->at;
  if (n == 0) {
    leave_at(j, at->ip);
    return false;
  }
  jit_look_ahead(j, b->plans, n);
  gi(j, I_SUB, host(BUDGET), n);
  seldom(j, jcc(j, SIGN), SPENT, at->ip, n, at);
  if (!some) at->code[ALL_COUNTED] = j->at;
  if (some && at->left) {
    const struct rm gone = going_at((u32)waits_at(b, at, true));
    gr(j, MOV, RAX, gone);
    gr(j, TEST, RAX, host(RAX));
    u8 *const none = jcc(j, EQUAL);
    wait_at(j, RAX, &b->places[at->after], false);
    store_constant(j, gone, 0);
    aim(none, j->at);
  }
  if (some && at->joins) {
    const struct rm waits = going_at((u32)waits_at(b, at, false));
    gr(j, MOV, RAX, waits);
    gr(j, TEST, RAX, host(RAX));
    u8 *const none = jcc(j, EQUAL);
    gr(j, OR, ACTIVE, host(RAX));
    store_constant(j, waits, 0);
    aim(none, j->at);
  }
  if (some && at->entered) {
    // All of them again, or it was entered where there's no way into the code for all.
    gr(j, CMP, ACTIVE, G(full));
    to_code(j, jcc(j, EQUAL), at, ALL_COUNTED);
  }

  ip = at->ip;
  for (u32 k = 0; k < n; k++) {
    const struct plan *const p = &b->plans[k];
    switch (p->what) {
    case P_LANES:
      if (!jit_calls(p, j->all)) {
        jit_lanes(j, p, k);
        break;
      } // fallthrough
    case P_RUN:
    case P_SEND:
    case P_SPECIAL: by_c(j, p, ip, n - k - 1); break;
    default: break;
    }
    if (k < n - 1) ip += p->s->i.bytes;
  }
  jit_flush(j, !some);
  if (last != NULL && last->i.form == FORM_BRANCH) {
    if (some) {
      apart(j, last, ip);
      return false;
    }
    const u32 window = (last->i.lanes == 32 ? ONES : BIT(last->i.lanes) - 1) << last->i.first;
    if (last->i.op != OP_JMPI && window != j->need) {
      // (Lanes that it isn't for part from the others.)
      apart(j, last, ip);
      return false;
    }
    together(j, last, ip);
    return true;
  }
  if (last != NULL && ends(last)) {
    store_constant(j, G(ran), ENDED);
    aim(jmp(j), j->leave);
    return false;
  }
  if (last != NULL || stopped) {
    leave_at(j, last != NULL ? ip + last->i.bytes : ip + b->plans[n - 1].s->i.bytes);
    return false;
  }
  return true;
}
static void seldoms(struct jit *j) {
  struct building *const b = j->building;
  for (u32 k = 0; k < b->seldoms; k++) {
    const struct seldom s = b->seldom[k];
    aim(s.from, j->at);
    switch (s.what) {
    case SPENT:
      gi(j, I_ADD, host(BUDGET), s.undone);
      store_constant(j, G(spent), 1);
      leave_at(j, s.ip);
      break;
    case LEFT_THERE:
      gi(j, I_ADD, host(BUDGET), s.undone);
      leave_at(j, s.ip);
      break;
    case STUCK_THERE:
      // (The place is there already. s.ip: what it is, or that eax has it.)
      if (s.undone != 0) gi(j, I_ADD, host(BUDGET), s.undone);
      if (s.ip != 0) store_constant(j, G(ran), s.ip);
      else gr(j, MOV_TO, RAX, G(ran));
      aim(jmp(j), j->leave);
      break;
    case NOT_ALL:
      gr(j, TEST, RAX, host(RAX));
      to(j, jcc(j, EQUAL), &b->places[s.place], false);
      // fallthrough
    case PARTED:
      j->all = false;
      apart(j, b->at[(s.ip - b->root) / 8], s.ip);
      break;
    }
  }
  b->seldoms = 0;
}

static u64 clock_ns(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (u64)now.tv_sec * 1000000000 + (u64)now.tv_nsec;
}
/** For perf, if it's asked for (B580_PERF_MAP=1): where which program's code is, in the file where it looks for that. */
static void tell_perf(const struct thread *t, u32 root, const u8 *from, const u8 *to) {
  static int wanted = -1;
  if (wanted < 0) wanted = getenv("B580_PERF_MAP") != NULL;
  if (!wanted) return;
  char name[64];
  snprintf(name, sizeof name, "/tmp/perf-%d.map", (int)getpid());
  FILE *const f = fopen(name, "a");
  if (f == NULL) return;
  fprintf(f, "%llx %llx EU 0x%llx+%x\n", (unsigned long long)from, (unsigned long long)(to - from), (unsigned long long)t->instructions, root);
  fclose(f);
}
enum built eu_jit_build(struct jit *j, struct card *c, struct thread *t, u32 root, u32 ran, u32 *known) {
  if (j->building == NULL) j->building = malloc(sizeof *j->building);
  if (j->building == NULL) bug("no memory");
  struct building *const b = j->building;
  const u64 began = clock_ns();
  struct program found = {0};
  b->root = root;
  b->jumps_n = b->seldoms = 0;
  const u32 many = look_for_code(b, c, t, &found);
  // (It's worth it once it has run often enough.)
  if (many == 0 || many <= *known || ran / 32 < many) return NOT_YET;
  *known = many;
  if (!look_for_places(b, &found)) return NEVER;
  // (And some for what all of its instructions have in common.)
  if (j->at + (u64)(many + LONGEST) * EACH > j->buffer + BUFFER || j->constants + many * 8 + 256 > CONSTANTS) return j->at == j->first ? NEVER : NO_ROOM;

  j->cr0 = t->cr0;
  j->need = found.need;
  u8 *const code = j->at;
  for (u32 some = 0; some < 2; some++) {
    bool on = false;
    for (u32 n = 0; n < b->places_n; n++) {
      if (b->jumps_n + 64 > JUMPS || b->seldoms + 2 * LONGEST > JUMPS || j->at + LONGEST * EACH / 2 > j->buffer + BUFFER) return NEVER;
      on = block(j, &b->places[n], t->grfs, some, on && !some && !b->places[n].entered);
    }
    seldoms(j);
  }
  for (u32 k = 0; k < b->jumps_n; k++) aim(b->jumps[k].from, b->places[b->jumps[k].to].code[b->jumps[k].which]);

  struct program *const p = eu_keep(sizeof *p);
  *p = found;
  p->instructions = t->instructions;
  p->cr0 = t->cr0;
  p->places_n = b->places_n;
  p->places = eu_keep(b->places_n * sizeof *p->places);
  memcpy(p->places, b->places, b->places_n * sizeof *p->places);
  for (u32 n = 0; n < p->places_n; n++) {
    const struct place *const at = &p->places[n];
    if (at->n == 0) continue;
    // (Where the code for all goes on into a block it has registers in the host's: the other code has none, and does for all lanes, too.)
    struct landing *const l = eu_keep(sizeof *l);
    *l = (struct landing){.program = p, .ip = at->ip, .n = at->n, .code = {at->code[at->entered ? ALL : SOME], at->code[SOME]}};
    at->s->landing = l;
  }
  tell_perf(t, root, code, j->at);
  j->counts.programs++;
  j->counts.instructions += many;
  j->counts.bytes += (u64)(j->at - code);
  j->counts.ns += clock_ns() - began;
  return BUILT;
}

// ------------------------------------------------------------------ running

// (Clang's sanitizer looks for a function's type before its code, where translated code has none.)
#ifdef __clang__
__attribute__((no_sanitize("function")))
#endif
bool eu_jit_run(struct jit *j, struct card *c, struct thread *t, const struct landing *l, struct whose *w, u64 most, enum ran *ran) {
  struct program *const p = l->program;
  struct going *const g = &j->going;
  const u32 total = w->active | w->waiting;
  if (most < l->n || l->ip != t->ip || p->instructions != t->instructions || p->cr0 != t->cr0) return false;
  if (total == ONES && p->need != ONES) return false;
  if (!eu_same_pages(c, t, p->pages, p->pages_n, &p->looked)) return false;
  // Lanes that wait have to do so where that's known.
  u16 at[LANES];
  for (u32 m = w->waiting; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    u32 low = 0, high_ = p->places_n;
    while (low + 1 < high_) {
      const u32 middle = (low + high_) / 2;
      if (p->places[middle].ip <= t->at[n]) low = middle;
      else high_ = middle;
    }
    const struct place *const there = &p->places[low];
    if (there->ip != t->at[n] || !(w->left >> n & 1 ? there->left : there->joins)) return false;
    at[n] = (u16)low;
  }
  for (u32 m = w->waiting; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    if (w->left >> n & 1) g->gone[at[n]] |= BIT(n);
    else g->waits[at[n]] |= BIT(n);
  }
  g->active = w->active;
  g->total = total;
  // (If the thread hasn't those lanes that the program is for, they never all run: some that there isn't is asked for then.)
  g->full = total == p->need ? total : total | (~total & (0 - ~total));
  const i32 budget = most > 1 << 30 ? 1 << 30 : (i32)most;
  g->budget = budget;
  g->card = c;
  g->run = w->run;
  g->program = p;
  g->ran = RUNS;
  g->spent = 0;
  j->enter(t, g, l->code[g->active == g->full ? ALL : SOME]);
  *ran = g->ran;
  w->spent = g->spent;
  t->ran += (u64)(budget - g->budget);
  j->counts.done += (u64)(budget - g->budget);
  w->active = g->active;
  w->waiting = total & ~g->active;
  w->left = 0;
  for (u32 n = 0, rest = w->waiting; rest != 0 && n < p->places_n; n++) {
    const u32 here = g->waits[n] | g->gone[n];
    if (here == 0) continue;
    w->left |= g->gone[n];
    for (u32 m = here; m != 0; m &= m - 1) t->at[__builtin_ctz(m)] = p->places[n].ip;
    g->waits[n] = g->gone[n] = 0;
    rest &= ~here;
  }
  // (Where those are who run is for whoever goes on to say.)
  return true;
}

struct eu_jit_counts eu_jit_counts(const struct jit *j) { return j == NULL ? (struct eu_jit_counts){0} : j->counts; }

#else // Another host: nothing's translated.

struct eu_jit_counts eu_jit_counts(const struct jit *j) { return (struct eu_jit_counts){0}; }
struct jit *eu_jit_new(void) { return NULL; }
void eu_jit_forget(struct jit *j) {}
enum built eu_jit_build(struct jit *j, struct card *c, struct thread *t, u32 root, u32 ran, u32 *known) { return NEVER; }
bool eu_jit_run(struct jit *j, struct card *c, struct thread *t, const struct landing *l, struct whose *w, u64 most, enum ran *ran) { return false; }

#endif
