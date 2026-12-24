// The program, before anything's made of it: its instructions, the blocks they
// come in, who may wait where, and which registers are still wanted where.
#include "gpu_code.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void gc_fail(struct gc *g, const char *fmt, ...) {
  if (g->failed) return;
  g->failed = true;
  va_list args;
  va_start(args, fmt);
  vsnprintf(g->m->why, sizeof g->m->why, fmt, args);
  va_end(args);
}
static void *room(size_t n) {
  void *const p = calloc(1, n);
  if (p == NULL) bug("no memory for a shader");
  return p;
}

// ------------------------------------------------------------------ reading

/** By place / 8: whether an instruction was read there (+ 1, as they were read), and whether a block begins there. */
struct places {
  u32 *step;
  bool *begins;
  u32 *todo, todo_n;
};
static bool inside(const struct gc *g, u32 ip) { return ip < g->a->bytes && ip % 8 == 0; }

/** 32 lanes are done as two instructions of sixteen: eu.c's clobbers(). */
static bool clobbers(const struct gc *g, const struct inst *i) {
  if (i->lanes != 32 || i->dst.indirect) return false;
  u16 to[256], from[256];
  const u32 many = eu_bytes(g->who, i, &i->dst, false, 0xffff, to);
  u8 written[ARF0 + ARF_BYTES] = {0};
  for (u32 n = 0; n < many; n++) written[to[n]] = 1;
  for (u32 k = 0; k < i->sources && many != 0; k++) {
    if (i->src[k].file == IMM || i->src[k].indirect) continue;
    const u32 read = eu_bytes(g->who, i, &i->src[k], true, 0xffff0000, from);
    for (u32 n = 0; n < read; n++)
      if (written[from[n]]) return true;
  }
  return false;
}
static bool is_control(const struct operand *o) { return o->file == ARF && !o->indirect && o->nr >> 4 == A_CONTROL; }
/** Why a thread has to stop before it, whatever it's asked for; NULL: it hasn't. (What depends on cr0 is asked once that's known.) */
static const char *stops(const struct gc *g, const struct inst *i, u32 ip) {
  if (eu_refuses(i, g->a->grfs) != NULL) return "the hardware doesn't do that";
  if (i->first + i->lanes > LANES) return "it has lanes beyond the 32nd";
  switch (i->form) {
  case FORM_NOP: return NULL;
  case FORM_DPAS: return "dpas isn't translated";
  case FORM_BRANCH:
    if (i->op == OP_CALL || i->op == OP_CALLA || i->op == OP_RET) return "calls aren't translated";
    if (i->op < OP_JMPI || i->op > OP_JOIN || i->src[0].file != IMM) return "a jump to where a register says isn't translated";
    return NULL;
  case FORM_SEND: return gc_send_cannot(g, i, ip);
  }
  if (i->op == OP_SYNC) {
    if (i->function == S_BAR) return g->a->group != 0 && g->a->barriers && i->no_mask ? NULL : "a barrier where there's no group";
    return i->function == S_NOP || i->function == S_ALLRD || i->function == S_ALLWR || i->function == S_FENCE ? NULL : "sync.host isn't translated";
  }
  return NULL;
}
static void begins(struct places *p, u32 ip) {
  if (p->begins[ip / 8]) return;
  p->begins[ip / 8] = true;
  p->todo[p->todo_n++] = ip;
}
/** It waits for others of its group. */
bool gc_is_bar(const struct gc_step *s) { return s->stops == NULL && s->i.op == OP_SYNC && s->i.function == S_BAR; }
const struct gc_step *gc_first_of_block(const struct gc *g, const struct gc_step *step) {
  const u32 k = (u32)(step - g->steps);
  for (u32 n = 0; n < g->blocks_n; n++) {
    const struct gc_block *const b = &g->blocks[n];
    if (k >= b->first && k < b->first + b->count) return g->steps + b->first;
  }
  return step;
}
/** It goes on with what lies behind it, here or on the CPU. */
static bool stays(const struct gc_step *s) { return !s->lost_way && s->i.form != FORM_BRANCH && !(s->i.form == FORM_SEND && s->i.ends); }
/** A jump whose ways are known. */
static bool jumps(const struct gc_step *s) { return !s->lost_way && s->i.form == FORM_BRANCH; }
/** Where a break's lanes go on: behind the loop's end, if that's what it names. */
static bool is_loop_end(const struct gc *g, u32 ip) {
  struct inst i;
  return inside(g, ip) && ip + 16 <= g->a->bytes + 16 && eu_decode((const u32 *)(const void *)(g->a->code + ip), &i) == NULL && i.op == OP_WHILE;
}
static void read_from(struct gc *g, struct places *p, u32 ip) {
  while (!g->failed && inside(g, ip) && p->step[ip / 8] == 0) {
    if (g->steps_n == GC_MOST) {
      gc_fail(g, "it has more than %u instructions", (u32)GC_MOST);
      return;
    }
    struct gc_step *const s = &g->steps[g->steps_n++];
    p->step[ip / 8] = g->steps_n;
    s->ip = ip;
    if (eu_decode((const u32 *)(const void *)(g->a->code + ip), &s->i) != NULL) {
      s->stops = "it's no instruction";
      s->i = (struct inst){.bytes = 8, .form = FORM_NOP};
      s->lost_way = true;
      return;
    }
    s->stops = stops(g, &s->i, ip);
    s->lost_way = s->i.form == FORM_BRANCH && s->stops != NULL;
    s->halves = s->stops == NULL && s->i.form != FORM_SEND && s->i.form != FORM_BRANCH && s->i.form != FORM_NOP && clobbers(g, &s->i);
    if (stays(s)) {
      ip += s->i.bytes;
      if (gc_is_bar(s) && inside(g, ip)) begins(p, ip);
      continue;
    }
    if (!jumps(s)) return;
    const u32 to[3] = {ip + s->i.bytes, ip + (u32)s->i.jip, ip + (u32)s->i.uip};
    for (u32 k = 0; k < 3; k++)
      if (inside(g, to[k])) begins(p, to[k]);
    return;
  }
}

static int by_place(const void *a, const void *b) {
  const u32 x = ((const struct gc_step *)a)->ip, y = ((const struct gc_step *)b)->ip;
  return x < y ? -1 : x > y;
}
static u32 block_at(const struct gc *g, u32 ip) {
  u32 low = 0, high = g->blocks_n;
  while (low < high) {
    const u32 k = (low + high) / 2;
    if (g->blocks[k].ip < ip) low = k + 1;
    else high = k;
  }
  return low < g->blocks_n && g->blocks[low].ip == ip ? low : GC_NONE;
}
/** A place that isn't in the program is a block of its own, where the thread stops. */
static void outside(struct gc *g, u32 *places, u32 *n, u32 ip) {
  if (inside(g, ip)) return;
  for (u32 k = 0; k < *n; k++)
    if (places[k] == ip) return;
  if (*n < GC_BLOCKS) places[(*n)++] = ip;
}
static int up(const void *a, const void *b) {
  const u32 x = *(const u32 *)a, y = *(const u32 *)b;
  return x < y ? -1 : x > y;
}

static void make_blocks(struct gc *g, const struct places *p) {
  // (Steps are in the order they were read in, so far.)
  qsort(g->steps, g->steps_n, sizeof *g->steps, by_place);
  u32 *const beyond = room(GC_BLOCKS * 4), out = 0;
  for (u32 k = 0; k < g->steps_n; k++) {
    const struct gc_step *const s = &g->steps[k];
    if (stays(s)) outside(g, beyond, &out, s->ip + s->i.bytes);
    else if (jumps(s)) {
      outside(g, beyond, &out, s->ip + s->i.bytes);
      outside(g, beyond, &out, s->ip + (u32)s->i.jip);
      outside(g, beyond, &out, s->ip + (u32)s->i.uip);
    }
  }
  qsort(beyond, out, 4, up);
  g->blocks = room((out + g->steps_n + 1) * sizeof *g->blocks);
  u32 b = 0, o = 0;
  bool open = false;
  for (u32 k = 0; k < g->steps_n; k++) {
    const struct gc_step *const s = &g->steps[k];
    const bool behind = open && g->steps[k - 1].ip + g->steps[k - 1].i.bytes == s->ip;
    while (o < out && beyond[o] < s->ip) g->blocks[b++] = (struct gc_block){.ip = beyond[o++], .ends = true, .lost_way = true};
    if (!behind || p->begins[s->ip / 8]) g->blocks[b++] = (struct gc_block){.ip = s->ip, .first = k};
    g->blocks[b - 1].count++;
    open = stays(s) && !gc_is_bar(s);
  }
  while (o < out) g->blocks[b++] = (struct gc_block){.ip = beyond[o++], .ends = true, .lost_way = true};
  g->blocks_n = b;
  free(beyond);
  if (b > GC_BLOCKS) {
    gc_fail(g, "it has more than %u blocks", (u32)GC_BLOCKS);
    return;
  }
  for (u32 k = 0; k < b; k++) {
    struct gc_block *const x = &g->blocks[k];
    x->next = x->jip = x->uip = GC_NONE;
    x->done = x->count;
    if (x->count == 0) continue;
    const struct gc_step *const s = &g->steps[x->first + x->count - 1];
    x->lost_way = s->lost_way;
    if (stays(s) || jumps(s)) {
      x->next = block_at(g, s->ip + s->i.bytes);
      if (x->next == GC_NONE) gc_fail(g, "its instructions lie over each other");
    } else x->ends = true;
    if (!jumps(s)) continue;
    x->jip = block_at(g, s->ip + (u32)s->i.jip);
    x->uip = block_at(g, s->ip + (u32)s->i.uip);
    if (x->jip == GC_NONE || x->uip == GC_NONE) gc_fail(g, "a jump goes to the middle of an instruction");
    else if (s->i.op == OP_BREAK && is_loop_end(g, s->ip + (u32)s->i.uip)) g->blocks[x->uip].left = true;
  }
}

// --------------------------------------------------------------------- cr0

/** What a step makes of it. */
static void change_cr0(const struct gc *g, const struct gc_step *s, u32 *cr0, bool *lost) {
  const struct inst *const i = &s->i;
  if (i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_NOP || i->op == OP_SYNC || !is_control(&i->dst)) return;
  const struct operand *const a = &i->src[0], *const b = &i->src[1];
  const bool whole = i->lanes == 1 && i->no_mask && i->predicate == P_NONE && i->dst.sub == 0 && type_size(i->dst.type) == 4 && !type_float(i->dst.type);
  const bool mine = is_control(a) && a->sub == 0 && type_size(a->type) == 4 && !a->negate, given = b->file == IMM && type_size(b->type) == 4;
  if (whole && i->op == OP_MOV && a->file == IMM && type_size(a->type) == 4 && !type_float(a->type)) {
    *cr0 = (u32)a->imm;
    *lost = false;
  } else if (whole && mine && given && i->op == OP_AND) *cr0 &= (u32)b->imm;
  else if (whole && mine && given && i->op == OP_OR) *cr0 |= (u32)b->imm;
  else if (whole && mine && given && i->op == OP_XOR) *cr0 ^= (u32)b->imm;
  else *lost = true;
}
static void go_through(struct gc *g, u32 to, u32 cr0, bool lost, bool *more) {
  if (to == GC_NONE) return;
  struct gc_block *const b = &g->blocks[to];
  if (b->seen && (b->lost || (!lost && b->cr0 == cr0))) return;
  b->lost = b->seen ? true : lost;
  b->cr0 = cr0;
  b->seen = *more = true;
}
static void find_cr0(struct gc *g) {
  bool more = true;
  g->blocks[0].seen = true;
  g->blocks[0].cr0 = g->a->cr0;
  while (more) {
    more = false;
    for (u32 n = 0; n < g->blocks_n; n++) {
      const struct gc_block *const b = &g->blocks[n];
      if (!b->seen) continue;
      u32 cr0 = b->cr0;
      bool lost = b->lost;
      for (u32 k = 0; k < b->count; k++) {
        struct gc_step *const s = &g->steps[b->first + k];
        s->cr0 = cr0;
        s->lost = lost;
        change_cr0(g, s, &cr0, &lost);
      }
      go_through(g, b->next, cr0, lost, &more);
      go_through(g, b->jip, cr0, lost, &more);
      go_through(g, b->uip, cr0, lost, &more);
    }
  }
}
/** The way floats are for the module: cr0 as most of the float instructions have it. Those that have another, and mind, stop. */
static void choose_cr0(struct gc *g) {
  struct {
    u32 cr0, n;
  } seen[8] = {0};
  u32 best = 0;
  for (u32 k = 0; k < g->steps_n; k++) {
    const struct gc_step *const s = &g->steps[k];
    if (s->stops != NULL || s->lost || !gc_alu_floats(&s->i)) continue;
    const u32 cr0 = s->cr0 & (3 << CR_ROUND | CR_KEEP_DF | CR_KEEP_F | CR_KEEP_HF);
    for (u32 n = 0; n < COUNT(seen); n++) {
      if (seen[n].n != 0 && seen[n].cr0 != cr0) continue;
      seen[n].cr0 = cr0;
      seen[n].n++;
      if (seen[n].n > seen[best].n) best = n;
      break;
    }
  }
  g->cr0 = seen[best].cr0;
}
static void choose_stops(struct gc *g) {
  for (u32 k = 0; k < g->steps_n; k++) {
    struct gc_step *const s = &g->steps[k];
    if (s->stops != NULL || s->i.form == FORM_SEND || s->i.form == FORM_BRANCH || s->i.form == FORM_NOP || s->i.op == OP_SYNC) continue;
    if (is_control(&s->i.dst)) {
      u32 cr0 = s->cr0;
      bool lost = s->lost;
      change_cr0(g, s, &cr0, &lost);
      if (lost) s->stops = "nobody knows what cr0 is then";
      continue;
    }
    if (s->lost && gc_alu_floats(&s->i)) s->stops = "nobody knows what cr0 is there";
    else s->stops = gc_alu_cannot(g, &s->i, s->cr0);
  }
  for (u32 n = 0; n < g->blocks_n; n++) {
    struct gc_block *const b = &g->blocks[n];
    for (u32 k = 0; k < b->count; k++)
      if (g->steps[b->first + k].stops != NULL) {
        b->done = k + 1;
        b->ends = true;
        break;
      }
  }
}

// ---------------------------------------------------------------- who waits

static bool has(const u64 *set, u32 at) { return set[at / 64] >> (at % 64) & 1; }
bool gc_waits(const struct gc_block *b, u32 at) { return has(b->waits, at); }
bool gc_nobody_waits(const struct gc *g, const struct gc_block *b) {
  u64 any = 0;
  for (u32 w = 0; w < g->waits_n; w++) any |= b->waits[w];
  return any == 0;
}
/** eu.c's flow(): where a thread goes on after a block, here or on the CPU, and where lanes may wait then besides those who did already. */
u32 gc_ways(const struct gc *g, const struct gc_block *b, struct gc_way *ways) {
  if (b->next == GC_NONE) return 0;
  ways[0] = (struct gc_way){.to = b->next};
  if (b->jip == GC_NONE) return 1;
  const u32 op = g->steps[b->first + b->count - 1].i.op;
  switch (op) {
  case OP_JMPI: ways[1] = (struct gc_way){.to = b->jip}; return 2;
  case OP_IF:
  case OP_BRD:
    ways[0] = (struct gc_way){b->next, {b->jip}, 1};
    ways[1] = (struct gc_way){b->jip, {b->jip}, 1};
    return 2;
  case OP_ELSE:
    ways[0] = (struct gc_way){b->next, {b->uip}, 1};
    ways[1] = (struct gc_way){b->jip, {b->uip}, 1};
    ways[2] = (struct gc_way){b->uip, {b->uip}, 1};
    return 3;
  case OP_WHILE: ways[1] = (struct gc_way){b->jip, {b->next}, 1}; return 2;
  case OP_BREAK:
  case OP_CONT:
  case OP_HALT:
  case OP_GOTO:
  case OP_BRC: {
    const u32 away = gc_away(g, b);
    ways[0] = (struct gc_way){b->next, {away}, 1};
    ways[1] = (struct gc_way){b->jip, {away}, 1};
    if (op == OP_BREAK) return 2;
    ways[2] = (struct gc_way){b->uip, {away, b->next}, 2};
    return 3;
  }
  }
  // (Whoever's alone is here, and goes on.)
  if (gc_nobody_waits(g, b)) return 1;
  ways[1] = (struct gc_way){.to = b->jip};
  return 2;
}
u32 gc_away(const struct gc *g, const struct gc_block *b) {
  return g->steps[b->first + b->count - 1].i.op == OP_BREAK && g->blocks[b->uip].left ? g->blocks_n + b->uip : b->uip;
}
/** A thread goes from b to a way's block: lanes wait where they did, and may at more; nobody waits where the thread is. */
static bool flows(struct gc *g, const struct gc_block *b, const struct gc_way *way, u64 *now) {
  struct gc_block *const t = &g->blocks[way->to];
  memcpy(now, b->waits, g->waits_n * 8);
  for (u32 k = 0; k < way->many; k++) now[way->at[k] / 64] |= BIT64(way->at[k] % 64);
  now[way->to / 64] &= ~BIT64(way->to % 64);
  // (Who left a loop goes on right behind its end once that's come to.)
  const u32 mine = g->blocks_n + way->to;
  if (has(now, mine)) {
    now[mine / 64] &= ~BIT64(mine % 64);
    if (t->next != GC_NONE) now[t->next / 64] |= BIT64(t->next % 64);
  }
  bool changed = !t->seen;
  t->seen = true;
  for (u32 w = 0; w < g->waits_n; w++) {
    changed |= (now[w] & ~t->waits[w]) != 0;
    t->waits[w] |= now[w];
  }
  return changed;
}
static void find_waits(struct gc *g) {
  g->waits_n = (2 * g->blocks_n + 63) / 64;
  for (u32 n = 0; n < g->blocks_n; n++) {
    g->blocks[n].waits = room(g->waits_n * 8);
    g->blocks[n].seen = false;
  }
  u64 *const now = room(g->waits_n * 8);
  g->blocks[0].seen = true;
  for (bool more = true; more;) {
    more = false;
    for (u32 n = 0; n < g->blocks_n; n++) {
      if (!g->blocks[n].seen) continue;
      struct gc_way ways[3];
      const u32 many = gc_ways(g, &g->blocks[n], ways);
      for (u32 k = 0; k < many; k++) more |= flows(g, &g->blocks[n], &ways[k], now);
    }
  }
  free(now);
}

// ----------------------------------------------------- registers still wanted

/** One is wanted: by a lane for itself, or by anybody. */
static void want(u8 *live, u32 at, u32 who) {
  if (at >= GC_BYTES) return;
  live[at] = live[at] == 0 || live[at] == who ? (u8)who : ANY;
}
/** The bytes of a flag register that an instruction's lanes have: true if they're whole ones. */
static bool flag_bytes(const struct inst *i, u32 *from, u32 *many) {
  const u32 shift = (i->flag & 1) * 16 + i->first;
  *from = ARF0 + FLAGS + (i->flag >> 1) * 4 + shift / 8;
  *many = i->lanes / 8;
  return i->lanes >= 8 && shift + i->lanes <= 32;
}
/** Whether bit n (of a half, if there are no more than 16 lanes) is lane n's: only then "each lane its own" says whose it is. */
static bool own_bits(const struct gc *g, const struct inst *i) { return g->a->lanes > 16 ? (i->flag & 1) == 0 : i->first + i->lanes <= 16; }
/** By its predicate: each lane its own bit, or somebody all of them. */
static void want_flag(const struct gc *g, u8 *live, const struct inst *i) {
  u32 from, many;
  if (i->predicate == P_NONE) return;
  if (flag_bytes(i, &from, &many) && own_bits(g, i) && !i->no_mask && (i->predicate == P_NORMAL || i->op == OP_SEL)) {
    for (u32 k = 0; k < many; k++) want(live, from + k, EACH);
    return;
  }
  for (u32 k = 0; k < 4; k++) want(live, ARF0 + FLAGS + (i->flag >> 1) * 4 + k, ANY);
}
static bool null(const struct operand *o) { return o->file == ARF && o->nr >> 4 == A_NULL && !o->indirect; }
static void wants_run(u8 *live, u32 from, u32 bytes, u32 who) {
  for (u32 k = 0; k < bytes; k++) want(live, from + k, who);
}
/** What a message reads, by the registers that it's of. */
static void want_message(const struct gc *g, const struct inst *i, u8 *live) {
  const u32 grfs = g->a->grfs;
  u32 many = i->descriptor >> 25 & 15, more = i->second_length;
  if (i->descriptor_in_a0) many = 15;
  if (i->extended_in_a0 && !i->bindless) more = 31;
  if (i->descriptor_in_a0 || i->extended_in_a0) wants_run(live, ARF0 + ADDRESS, 32, ANY);
  const u32 a = i->src[0].nr, b = i->src[1].nr;
  if (a + many > grfs) many = grfs > a ? grfs - a : 0;
  if (i->src[1].file != GRF) more = 0;
  if (b + more > grfs) more = grfs > b ? grfs - b : 0;
  const u32 d = i->descriptor, wide = d >> 7 & 3, op = d & 63;
  const bool memory = !i->descriptor_in_a0 && (i->function == TO_UGM || i->function == TO_SLM) && op != 3 && op != 7 && wide != 0 && !(d >> 15 & 1);
  if (memory && i->lanes >= 8 && !i->no_mask) {
    // Of each lane its own address and numbers.
    static const u8 IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 4};
    const u32 each = 1u << wide, size = IN_REGISTERS[d >> 9 & 7], step = ((i->lanes > 16 ? 32 : 16) * size + 63) / 64 * 64;
    for (u32 k = 0; k < many * 64; k++) {
      const u32 lane = k / each;
      want(live, a * 64 + k, lane < i->lanes ? lane + i->first + 1 : ANY);
    }
    for (u32 k = 0; k < more * 64; k++) {
      const u32 lane = k % step / size;
      want(live, b * 64 + k, lane < i->lanes && i->lanes >= 16 ? lane + i->first + 1 : ANY);
    }
    return;
  }
  if (i->function == TO_SAMPLER && !i->descriptor_in_a0 && !i->no_mask && !gc_asks_neighbours(d)) {
    // The same, a register or two for each parameter, behind a header.
    const u32 header = d >> 19 & 1, small = d >> 29 & 1, wide_ones = !small && FIELD(d, 18, 17) == 2, size = small ? 2 : 4;
    for (u32 r = 0; r < many + more; r++) {
      const u32 at = (r < many ? a + r : b + r - many) * 64, first = r >= header && wide_ones ? (r - header) % 2 * 16 : 0;
      for (u32 k = 0; k < 64; k++) want(live, at + k, r >= header && first + k / size < i->lanes ? first + k / size + i->first + 1 : ANY);
    }
    return;
  }
  wants_run(live, a * 64, many * 64, ANY);
  wants_run(live, b * 64, more * 64, ANY);
}
/** Written by an instruction's lane n: nobody wants what was there, if all of them write, or if it's only wanted by that lane. */
static void done_with(u8 *live, u32 at, u32 bytes, const struct inst *i, u32 n) {
  for (u32 k = 0; k < bytes && at + k < GC_BYTES; k++)
    if (i->no_mask || live[at + k] == n + i->first + 1) live[at + k] = 0;
}
/** And what it writes to for sure, of what memory gives, or the sampler: each lane its own. */
static void gets_message(const struct gc *g, const struct inst *i, u8 *live) {
  const u32 d = i->descriptor, op = d & 63, kind = d >> 9 & 7;
  if (i->function == TO_SAMPLER && !i->descriptor_in_a0 && i->dst.file == GRF && i->predicate == P_NONE && !(d >> 19 & 1)) {
    // (With a header some components may be left out.)
    const u32 size = d >> 30 & 1 ? 2 : 4, two = size == 4 && !(FIELD(d, 18, 17) & 1) ? 2 : 1, there = (d >> 20 & 31) / two;
    for (u32 k = 0; k < (there < 4 ? there : 4); k++)
      for (u32 n = 0; n < i->lanes; n++) done_with(live, (i->dst.nr + k * two) * 64 + n * size, size, i, n);
    return;
  }
  if (i->descriptor_in_a0 || i->dst.file != GRF || (i->function != TO_UGM && i->function != TO_SLM) || (op != 0 && op != 2) || i->predicate != P_NONE) return;
  static const u8 IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0}, NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
  const u32 size = IN_REGISTERS[kind], to = i->dst.nr * 64u, end = (i->dst.nr + (d >> 20 & 31)) * 64;
  const bool some = op == 2, turned = !some && (d >> 15 & 1);
  const u32 many = some ? (u32)__builtin_popcount(d >> 12 & 15) : NUMBERS[d >> 12 & 7];
  if (turned) {
    for (u32 k = 0; k < many * size && i->no_mask && to + k < end && to + k < ARF0; k++) live[to + k] = 0;
    return;
  }
  // (Of fewer than sixteen lanes it goes by how many registers there are how they lie.)
  if (i->lanes < 16) return;
  const u32 step = ((i->lanes > 16 ? 32 : 16) * size + 63) / 64 * 64;
  for (u32 k = 0; k < many; k++)
    for (u32 n = 0; n < i->lanes; n++)
      if (to + k * step + (n + 1) * size <= end) done_with(live, to + k * step + n * size, size, i, n);
}
bool gc_sets_flags(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_DPAS || i->form == FORM_NOP || i->op == OP_SYNC) return false;
  return (i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL) || (i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM));
}
/** Back over a step: what was wanted after it, made what's wanted before. */
static void back_over(const struct gc *g, const struct gc_step *s, u8 *live) {
  const struct inst *const i = &s->i;
  if (i->form == FORM_NOP || i->op == OP_SYNC) return;
  if (i->form == FORM_BRANCH) {
    want_flag(g, live, i);
    return;
  }
  // (A condition is written for each lane that runs.)
  u32 flag, flags;
  if (gc_sets_flags(i) && i->predicate == P_NONE && flag_bytes(i, &flag, &flags))
    for (u32 k = 0; k < flags; k++)
      if (i->no_mask || (live[flag + k] == EACH && own_bits(g, i))) live[flag + k] = 0;
  const bool send = i->form == FORM_SEND;
  if (i->form == FORM_DPAS) {
    // (Its rows, in the order of its sources; eu_dpas().)
    const u32 bytes[3] = {i->repeat * i->lanes * type_size(i->src[0].type), i->depth * i->lanes * 4, i->repeat * i->depth * 4};
    for (u32 k = 0; k < 3; k++)
      if (i->src[k].file == GRF) wants_run(live, i->src[k].nr * 64 + i->src[k].sub, bytes[k] < 512 ? bytes[k] : 512, ANY);
    return;
  }
  if (!send && !(i->predicate != P_NONE && i->op != OP_SEL) && !i->dst.indirect) {
    // (Of a lane that doesn't run it stays as it was; so only what's wanted by the lane itself isn't, before.)
    for (u32 n = 0; n < i->lanes && !null(&i->dst); n++) {
      const i32 at = eu_lane(g->who, i, &i->dst, false, n);
      const u32 size = type_size(i->dst.type);
      if (at >= 0) done_with(live, (u32)at, size, i, n);
      if (at >= ARF0 + ACC && at < ARF0 + ACC + 128) done_with(live, ARF0 + ACC_HIGH + (((u32)at - ARF0 - ACC) & ~3u), 4, i, n);
    }
  }
  // (Those that take an accumulator without saying so, or leave something there.)
  const bool takes = i->op == OP_MAC || i->op == OP_MACH || i->op == OP_MACL, leaves = i->op == OP_ADDC || i->op == OP_SUBB || i->op == OP_MACH || i->op == OP_MACL;
  const u32 each = i->op != OP_MAC || !type_float(i->src[0].type) ? 4 : type_size(i->src[0].type);
  if (leaves && i->predicate == P_NONE)
    for (u32 n = 0; n < i->lanes; n++) {
      const u32 at = (n + i->first % 16) * 4 % 1024;
      done_with(live, ARF0 + ACC + at, 4, i, n);
      done_with(live, ARF0 + ACC_HIGH + at % 128, 4, i, n);
    }
  if (send) {
    gets_message(g, i, live);
    want_message(g, i, live);
  }
  want_flag(g, live, i);
  if (send) return;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == IMM || null(o)) continue;
    if (o->indirect) {
      wants_run(live, ARF0 + ADDRESS, 32, ANY);
      wants_run(live, 0, g->a->grfs * 64, ANY);
      continue;
    }
    for (u32 n = 0; n < i->lanes; n++) {
      const i32 at = eu_lane(g->who, i, o, true, n);
      const bool one = i->no_mask || (o->vstride == 0 && o->hstride == 0);
      if (at >= 0) wants_run(live, (u32)at, type_size(o->type), one ? ANY : n + i->first + 1);
    }
  }
  for (u32 n = 0; n < i->lanes && takes; n++) {
    const u32 at = (n + i->first % 16) * each % 1024, who = i->no_mask ? ANY : n + i->first + 1;
    wants_run(live, ARF0 + ACC + at, each, who);
    if (each == 4) wants_run(live, ARF0 + ACC_HIGH + at % 128, 4, who);
  }
}
static bool joins(u8 *to, const u8 *from) {
  if (memcmp(to, from, GC_BYTES) == 0) return false;
  bool changed = false;
  for (u32 k = 0; k < GC_BYTES; k++) {
    if (from[k] == 0 || to[k] == from[k] || to[k] == ANY) continue;
    to[k] = to[k] == 0 ? from[k] : ANY;
    changed = true;
  }
  return changed;
}
static void wanted_after(struct gc *g, const struct gc_block *b, u8 *live) {
  if (g->keep_all) memcpy(live, g->named, GC_BYTES);
  else memset(live, 0, GC_BYTES);
  if (b->next != GC_NONE) joins(live, g->blocks[b->next].live);
  if (b->jip != GC_NONE) joins(live, g->blocks[b->jip].live);
  if (b->uip != GC_NONE) joins(live, g->blocks[b->uip].live);
}
void gc_wanted_there(struct gc *g, const struct gc_block *b, u32 k, u8 *live) {
  wanted_after(g, b, live);
  // (Also of what's behind an instruction that every thread stops at: the CPU does that.)
  for (u32 n = b->count; n > k; n--) back_over(g, &g->steps[b->first + n - 1], live);
}
void gc_wanted(struct gc *g, const struct gc_block *b, u32 k, u8 *live) {
  gc_wanted_there(g, b, k, live);
  for (u32 n = 0; n < g->blocks_n; n++) {
    if (gc_waits(b, n)) joins(live, g->blocks[n].live);
    if (gc_waits(b, g->blocks_n + n) && g->blocks[n].next != GC_NONE) joins(live, g->blocks[g->blocks[n].next].live);
  }
}
/** Registers that some instruction writes, for whoever wants to see them all. */
static void find_named(struct gc *g) {
  for (u32 k = 0; k < g->steps_n; k++) {
    const struct inst *const i = &g->steps[k].i;
    u16 at[256];
    if (i->form == FORM_SEND && i->function == TO_SAMPLER && i->dst.file == GRF)
      for (u32 r = i->dst.nr; r < i->dst.nr + FIELD(i->descriptor, 24, 20) && r < g->a->grfs; r++) memset(&g->named[r * 64], ANY, 64);
    if (i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_NOP || i->op == OP_SYNC || i->dst.indirect) continue;
    const u32 many = eu_bytes(g->who, i, &i->dst, false, ONES, at);
    for (u32 n = 0; n < many; n++)
      if (at[n] < ARF0) memset(&g->named[at[n] & ~63u], ANY, 64);
  }
}
static void find_wanted(struct gc *g) {
  for (u32 n = 0; n < g->blocks_n; n++) g->blocks[n].live = room(GC_BYTES);
  static _Thread_local u8 live[GC_BYTES];
  for (bool more = true; more;) {
    more = false;
    for (u32 n = g->blocks_n; n-- > 0;) {
      const struct gc_block *const b = &g->blocks[n];
      wanted_after(g, b, live);
      for (u32 k = b->count; k-- > 0;) back_over(g, &g->steps[b->first + k], live);
      more |= joins(b->live, live);
    }
  }
}

/** A thread may stop before it. (Before others it may, too, by a loop that takes long; and a block's beginning.) */
static bool may_stop(const struct gc_step *s) { return s->stops != NULL || s->i.form == FORM_SEND || gc_is_bar(s); }
/**
 * Registers that come back of whoever stops: all that's wanted anywhere a thread can stop, or go on after that. It's so for a program,
 * wherever it's asked to begin.
 */
static void find_kept(struct gc *g) {
  static _Thread_local u8 live[GC_BYTES];
  for (u32 n = 0; n < g->blocks_n; n++) {
    const struct gc_block *const b = &g->blocks[n];
    bool all = false;
    for (u32 k = 0; k < g->blocks_n && !all; k++) {
      const struct gc_block *const from = &g->blocks[k];
      all = k >= n && (from->next == n || from->jip == n || from->uip == n);
    }
    for (u32 k = 0; k <= b->count; k++) {
      // (A block of nothing is a place outside of the program, where everybody stops.)
      const bool here = (k == 0 && (all || b->count == 0)) || (k < b->count && may_stop(&g->steps[b->first + k])) || (k > 0 && may_stop(&g->steps[b->first + k - 1]));
      if (!here) continue;
      gc_wanted(g, b, k, live);
      for (u32 at = 0; at < g->a->grfs * GRF_BYTES; at++)
        if (live[at] != 0) g->kept[at / GRF_BYTES / 64] |= BIT64(at / GRF_BYTES % 64);
    }
  }
}

/** Some bytes that a lane writes (its number + 1; 0: nobody knows whose they are): whether somebody else wants what was there. */
static void wanted_by_others(struct gc_step *s, const u8 *live, const u8 *waiting, u32 at, u32 bytes, u32 mine) {
  for (u32 q = at; q < at + bytes && q < GC_BYTES; q++) {
    s->idle_kept |= waiting[q] != 0 || (live[q] != 0 && live[q] != mine);
    s->off_kept |= waiting[q] != 0 || live[q] != 0;
  }
}
/** What's wanted of what a step writes, by those who don't run, and by those a predicate leaves out: if nobody does, it needn't be kept. */
static void find_keeps(struct gc *g) {
  static _Thread_local u8 live[GC_BYTES], waiting[GC_BYTES];
  for (u32 n = 0; n < g->blocks_n; n++) {
    const struct gc_block *const b = &g->blocks[n];
    memset(waiting, 0, sizeof waiting);
    for (u32 k = 0; k < g->blocks_n; k++) {
      if (gc_waits(b, k)) joins(waiting, g->blocks[k].live);
      if (gc_waits(b, g->blocks_n + k) && g->blocks[k].next != GC_NONE) joins(waiting, g->blocks[g->blocks[k].next].live);
    }
    wanted_after(g, b, live);
    for (u32 k = b->count; k-- > 0;) {
      struct gc_step *const s = &g->steps[b->first + k];
      const struct inst *const i = &s->i;
      if (i->form == FORM_SEND) {
        const u32 back = i->descriptor_in_a0 ? 31 : i->descriptor >> 20 & 31;
        // (Of a vector for each lane it's known whose a byte is: how they lie is as gets_message() has it.)
        static const u8 IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0};
        const u32 op = i->descriptor & 63, size = IN_REGISTERS[i->descriptor >> 9 & 7], to = i->dst.nr * 64u;
        const bool vectors = !i->descriptor_in_a0 && (i->function == TO_UGM || i->function == TO_SLM) && i->lanes >= 16 && size != 0 &&
                             (op == 2 || (op != 3 && !(i->descriptor >> 15 & 1)));
        const u32 step = ((i->lanes > 16 ? 32 : 16) * size + 63) / 64 * 64;
        for (u32 q = to; i->dst.file == GRF && q < to + back * 64u && q < ARF0; q++) {
          const u32 lane = vectors ? (q - to) % step / size : LANES;
          wanted_by_others(s, live, waiting, q, 1, lane < i->lanes ? lane + i->first + 1 : 0);
        }
      } else if (i->form != FORM_BRANCH && i->form != FORM_NOP && i->form != FORM_DPAS && i->op != OP_SYNC && !i->dst.indirect) {
        const bool leaves = i->op == OP_ADDC || i->op == OP_SUBB || i->op == OP_MACH || i->op == OP_MACL;
        for (u32 lane = 0; lane < i->lanes; lane++) {
          const u32 mine = lane + i->first + 1;
          const i32 at = null(&i->dst) ? -1 : eu_lane(g->who, i, &i->dst, false, lane);
          if (at >= 0) wanted_by_others(s, live, waiting, (u32)at, type_size(i->dst.type), mine);
          // (And what an accumulator has above 32 bits.)
          if (at >= ARF0 + ACC && at < ARF0 + ACC + 128) wanted_by_others(s, live, waiting, ARF0 + ACC_HIGH + (((u32)at - ARF0 - ACC) & ~3u), 4, mine);
          const u32 acc = (lane + i->first % 16) * 4 % 1024;
          if (leaves) wanted_by_others(s, live, waiting, ARF0 + ACC + acc, 4, mine), wanted_by_others(s, live, waiting, ARF0 + ACC_HIGH + acc % 128, 4, mine);
        }
        u32 flag, flags;
        if (gc_sets_flags(i) && !flag_bytes(i, &flag, &flags)) flag = ARF0 + FLAGS + (i->flag >> 1) * 4, flags = 4;
        for (u32 q = 0; gc_sets_flags(i) && q < flags; q++) {
          s->idle_flags |= waiting[flag + q] != 0 || (live[flag + q] != 0 && (live[flag + q] != EACH || !own_bits(g, i)));
          s->off_flags |= waiting[flag + q] != 0 || live[flag + q] != 0;
        }
      }
      back_over(g, s, live);
    }
  }
}
/**
 * A store to where a surface's state itself is named: that's how scratch memory is reached, which is the thread's own, and nobody minds if that's
 * written again. (gpu_code_mem.c's read_state() sees to it that it's nothing else.)
 */
static bool saves(const struct inst *i) {
  const u32 op = i->descriptor & 63;
  return i->function == TO_UGM && !i->descriptor_in_a0 && FIELD(i->descriptor, 30, 29) == 2 && (op == 4 || op == 6);
}
/** Whether memory was never written to, on any way to a step: the thread may be done anew then. */
static void find_fresh(struct gc *g) {
  for (u32 k = 0; k < g->steps_n; k++) g->saves |= g->steps[k].i.form == FORM_SEND && saves(&g->steps[k].i);
  bool *const wrote = room(g->blocks_n);
  for (bool more = true; more;) {
    more = false;
    for (u32 n = 0; n < g->blocks_n; n++) {
      const struct gc_block *const b = &g->blocks[n];
      bool now = wrote[n];
      for (u32 k = 0; k < b->count; k++) {
        struct gc_step *const s = &g->steps[b->first + k];
        s->fresh = !now;
        const u32 op = s->i.descriptor & 63;
        // (Loads are 0, 2 and 3; 31 is a fence. The sampler writes nothing.)
        now |= s->i.form == FORM_SEND && s->i.function != TO_SAMPLER && !saves(&s->i) && (s->i.descriptor_in_a0 || (op != 0 && op != 2 && op != 3 && op != 31));
      }
      const u32 to[3] = {b->next, b->jip, b->uip};
      for (u32 k = 0; k < 3; k++)
        if (to[k] != GC_NONE && now && !wrote[to[k]]) wrote[to[k]] = more = true;
    }
  }
  free(wrote);
}

bool gc_read(struct gc *g) {
  const u32 slots = g->a->bytes / 8 + 2;
  struct places p = {room(slots * 4), room(slots), room(slots * 4), 0};
  g->steps = room((g->a->bytes / 8 + 1) * sizeof *g->steps);
  if (g->a->bytes < 8 || g->a->bytes > GC_MOST * 16) gc_fail(g, "a program of %u bytes", g->a->bytes);
  else {
    begins(&p, 0);
    // (It may be behind what a thread stops at, where nothing else begins.)
    if (g->a->from != 0 && inside(g, g->a->from)) begins(&p, g->a->from);
  }
  while (p.todo_n > 0 && !g->failed) read_from(g, &p, p.todo[--p.todo_n]);
  if (!g->failed) make_blocks(g, &p);
  free(p.step);
  free(p.begins);
  free(p.todo);
  if (g->failed) return false;
  g->from = g->a->from == 0 ? 0 : block_at(g, g->a->from);
  if (g->from == GC_NONE) {
    gc_fail(g, "there's no instruction to go on from at byte %x", g->a->from);
    return false;
  }
  find_cr0(g);
  choose_cr0(g);
  choose_stops(g);
  find_waits(g);
  if (g->keep_all) find_named(g);
  find_wanted(g);
  find_kept(g);
  find_keeps(g);
  find_fresh(g);
  return !g->failed;
}
void gc_forget(struct gc *g) {
  for (u32 n = 0; n < g->blocks_n; n++) {
    free(g->blocks[n].waits);
    free(g->blocks[n].live);
  }
  free(g->blocks);
  free(g->steps);
}
