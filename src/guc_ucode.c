// With --ucode, GuC's own code is run instead of what guc_*.c do in its place:
// the file the driver loads, on the Xtensa of xtensa.c. This file is what's
// around that processor: memory, registers, interrupts. What of it is known
// was found by running GuC 70.72.1 and looking at what it does:
//
//   below 8000       the boot ROM's: here it's only what it leaves (below)
//   8000 and on      GuC's part of WOPCM: its offset 2000, the CSS header, is at a000
//   from WOPCM's end the GGTT, at its own addresses
//   ff800000 and on  registers, by their offsets
//
// c3f4 says why it starts (bit 0: after a reset; bit 1: it woke up; the upper
// 16 bits of a write are a mask), c008 for which GPU (61), 120014 and 12001c
// which device and revision. The boot ROM has functions for it (rom_call,
// below), among them the check of HuC's signature. The hardware's table it has
// from there, too: here there's none, so it says that, and GET_HWCONFIG is
// answered by guc_ask.c. The host's
// interrupt is line 12, its cause c590's bit 0; it interrupts the host by
// 190000: the reasons, its class from bit 16 on, its instance from bit 20 on.
// What else interrupts it, its timer for one, does so by a tree like the
// host's (guc_irq.c), and engines' reports by line 17.
//
// Only that file is run (guc.c knows it by its hash). Registers the card knows
// are the card's; any other holds what was written.
#include "host.h"
#include "guc.h"
#include "xtensa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WOPCM_AT = 0x8000, KERNEL_AT = 0x2000, ENTRY = 0xa544, REGISTERS = 0xff800000, REGISTER_BYTES = 8 << 20 };
enum { GET_HWCONFIG = 0x4100 };
enum { HOST_LINE = 12, CAUSE = 0xc590, WHY = 0xc3f4, INTERRUPTS = 0x190000 };
/** Instructions in a turn of the card's: less than a millisecond, even if it only talks to registers. */
enum { SLICE = 20000 };

/**
 * Its engines' reports, a queue for each class: how many there are, and where a report is taken from by reading twice. One is 64 bits, as
 * Linux knows it from the engines' status pages (xe_execlist.c, i915's xehp_csb_parse): 0 by the ports as they were just loaded, 8:4 the
 * engine's instance, 25:10 the context it's gone to, by its number in the descriptor (ffff: none); 35:32 why, 57:42 the one that left.
 */
static const struct {
  u8 class;
  u32 count, port;
} QUEUES[5] = {{0, 0xc5c0, 0xc5b0}, {3, 0xc5c4, 0xc5b4}, {1, 0xc5c8, 0xc5b8}, {2, 0xc5cc, 0xc5bc}, {5, 0xc5e4, 0xc5e0}};
/**
 * Its timer: a174 is how long from now on, in ticks of 19.2 MHz, times two, and bit 0; then there is an interrupt (ARAT). 0 stops it. So it is
 * 38400 | 1 for a time slice of 1 ms. (It writes 0 to a170 before each: what that is, is not known.)
 */
enum { TIMER = 0xa174, TIMER_MASK = 0xa168, ARAT = BIT(9), BANK_LINE = 22 };
enum { QUEUED = 128, ENGINES_LINE = 17, ENGINES_CAUSE = 0xc5f0, NO_CONTEXT = 0xffff };
/**
 * The boot ROM's functions, which are C's here (rom_call): at 7ff8 is where the table of them is, four addresses, which GuC looks
 * up each time it calls one. Known of them, from what they're given and what it does with what they give:
 *
 *   0  something of the hardware: (2, 0, &where) for its table (GET_HWCONFIG). a5a5 is success, and it reads the table from
 *      `where` on then. Here there's no such function
 *   3  how many bytes 1 needs to work in, which are taken from the stack
 *   1  (a key, HuC's signature, those bytes): the key is a modulus of 96 words, and the exponent, 65537. It has two, and takes
 *      the one HuC's ukernel_info asks for (15:8: 1 is the production key) as that was when it started. What this gives back
 *      isn't looked at, nor is what 2 does
 *   2  (the twelve words from c140 on, those bytes, &good): if good isn't 0 then, it sets HUC_KERNEL_LOAD_INFO's bit 0
 *
 * So 1 opens the signature, and 2 says whether it's one of that hash; what's between them is their own affair. Before that it
 * looks at c0c8 (guc.c's huc_found): 0 there is an error, 30b, and another GPU's HuC is 20. With bit 2 of 9120 set, which isn't
 * known here and so 0, it asks for none of this, and HuC isn't authenticated.
 */
enum { ROM_WAY = 0x7ff8, ROM_TABLE = 0x100, ROM_CODE = 0x200, ROM_SUCCESS = 0xa5a5 };
struct ucode {
  struct uc *u;
  struct xt *x;
  u8 *wopcm;
  u32 wopcm_bytes;
  /** What it wrote to registers the card doesn't know. */
  u32 *others;
  bool runs;
  /** Its log's address (0: it has none), and how far that was read. */
  u32 log, told;
  /** What the engines of a class have to tell it, by enum engine_class' place in QUEUES. */
  struct queue { u32 words[QUEUED]; u32 first, n; } from[5];
  struct guc_irq irq;
  // (Up to here tests/ucprobe.c has it, too.)
  /** Contexts that met a catastrophic error and that it hasn't heard of yet (guc_context_error()). */
  u32 lost[ENGINES], lost_n;
};

/** As the card has it: its own registers and its GT's are at the GT's place. */
static u32 bar(const struct uc *u, u32 at) {
  // (VF_SW_FLAG: both have theirs at the main GT's place.)
  if (at >= 0x190240 && at < 0x190250) return u->sw_flag + at - 0x190240;
  return at < 0x40000 ? u->base + at : at;
}

static void lines(struct ucode *k) {
  for (u32 bank = 0; bank < 2; bank++) xt_interrupt(k->x, BANK_LINE + bank, k->irq.set[bank] != 0);
}
void guc_engine_interrupt(struct card *c, enum engine e, u32 reasons) {
  struct uc *u = c->guc == NULL ? NULL : uc_of(c, ENGINE[e].domain >= MEDIA);
  if (u == NULL || u->ucode == NULL || !u->ucode->runs) return;
  // (Not that it has gone to another context: its reports say so.)
  guc_irq_raise(&u->ucode->irq, e, reasons & ~BIT(8));
  lines(u->ucode);
}
static void timer_over(struct card *c, void *arg) {
  struct ucode *k = arg;
  if (!k->runs || (peek(c, k->u->base + TIMER_MASK) & ARAT)) return;
  guc_irq_raise(&k->irq, GUC_FROM_GTPM, ARAT);
  lines(k);
}
static void timer_set(struct ucode *k, u32 v) {
  never(k->u->c, timer_over, k);
  if (v & 1) later(k->u->c, (u64)(v >> 1) * 625 / 12, timer_over, k);
}

static u32 queue_take(struct ucode *k, u32 i) {
  struct queue *q = &k->from[i];
  if (q->n == 0) return 0;
  const u32 v = q->words[q->first];
  q->first = (q->first + 1) % QUEUED, q->n--;
  bool any = false;
  for (u32 j = 0; j < COUNT(k->from); j++) any |= k->from[j].n != 0;
  if (!any) xt_interrupt(k->x, ENGINES_LINE, false);
  return v;
}
/** A context's number, as reports have it. */
static u32 number(u64 descriptor) { return descriptor == 0 ? NO_CONTEXT : (u32)(descriptor >> 39) & 0xffff; }
void guc_switched(struct card *c, enum engine e, u64 to, u64 away, bool fresh, u32 detail) {
  struct ucode *k = uc_of(c, ENGINE[e].domain >= MEDIA)->ucode;
  if (k == NULL || !k->runs) return;
  for (u32 i = 0; i < COUNT(QUEUES); i++) {
    struct queue *q = &k->from[i];
    if (QUEUES[i].class != ENGINE[e].irq_class) continue;
    if (q->n + 2 > QUEUED) return say(c, UNKNOWN, "%s doesn't take what its engines tell it: one of %s's switches is lost", uc_name(k->u), ENGINE[e].name);
    q->words[(q->first + q->n++) % QUEUED] = (u32)fresh | (u32)ENGINE[e].irq_instance << 4 | number(to) << 10;
    q->words[(q->first + q->n++) % QUEUED] = detail | number(away) << 10;
    xt_interrupt(k->x, ENGINES_LINE, true);
  }
}
/**
 * What the GT's memory unit has to tell it: line 24, c5f4's bit 13, and which of it in c65c, where written 1s take it back. Bit 8 is that a
 * TLB's invalidation is done (it looks at PVC_GUC_TLB_INV_DESC0 after it has written that, too, but not if there's another by then), 10 page
 * faults, 11 their answers, 12 access counters.
 */
enum { MEMORY_LINE = 24, MEMORY_CAUSE = 0xc5f4, MEMORY = 0xc65c, TLB_DONE = BIT(8), FAULTS = BIT(10), ANSWERS = BIT(11) };
/**
 * The queues it gave for that at its start, from what the ADS says of them (guc_um_init_params): where in video memory (31:12, base_dpa), how
 * large (4 KiB, twice as large for each in 3:1), and that it's on (bit 0); the upper half; its head, which it writes; and the tail, in bytes.
 */
enum { FAULT_QUEUE = 0xcf88, ANSWER_QUEUE = 0xcfa8, HEAD = 8, TAIL = 12 };
/** How far the page faults' queue is written in memory: only when that's its tail it's read. (The others have no such register.) */
enum { FAULTS_THERE = 0xcfbc };

static void memory_raise(struct ucode *k, u32 cause) {
  k->others[MEMORY / 4] |= cause;
  xt_interrupt(k->x, MEMORY_LINE, true);
}
bool guc_tlb_done(struct card *c, int gt) {
  struct ucode *k = c->guc == NULL ? NULL : uc_of(c, gt)->ucode;
  if (k == NULL || !k->runs) return false;
  memory_raise(k, TLB_DONE);
  return true;
}
/** Puts words into one of the queues; false: there's none, or no place in it. */
static bool memory_tells(struct ucode *k, u32 queue, const u32 *w, u32 bytes, u32 cause) {
  u32 *const q = &k->others[queue / 4];
  const u32 size = PAGE << FIELD(q[0], 3, 1), tail = q[TAIL / 4] % size, next = (tail + bytes) % size;
  if (!(q[0] & 1) || next == q[HEAD / 4] % size) return false;
  void *const to = vram(k->u->c, ((u64)q[1] << 32 | (q[0] & 0xfffff000)) + tail, bytes, uc_name(k->u));
  if (to == NULL) return false;
  memcpy(to, w, bytes);
  q[TAIL / 4] = next;
  if (queue == FAULT_QUEUE) k->others[FAULTS_THERE / 4] = next;
  memory_raise(k, cause);
  return true;
}
void guc_page_fault(struct card *c, enum engine e, u32 asid, u64 va, bool write) {
  struct ucode *k = uc_of(c, ENGINE[e].domain >= MEDIA)->ucode;
  if (k == NULL || !k->runs) return;
  // struct xe_guc_pagefault_desc, which GuC gives the host as it is (6002): its engine as interrupts have it, "not present" (0).
  const u32 w[4] = {(u32)ENGINE[e].irq_instance << 19 | (u32)ENGINE[e].irq_class << 25, asid << 12, ((u32)va & 0xfffff000) | (write ? 1 : 0),
                    (u32)(va >> 32)};
  if (!memory_tells(k, FAULT_QUEUE, w, sizeof w, FAULTS))
    say(c, UNKNOWN, "%s isn't told of %s's page fault at %llx: it has no queue for that (the ADS's um_init_data), or that's full",
        uc_name(k->u), ENGINE[e].name, (unsigned long long)va);
}
void guc_page_fault_answered(struct card *c, int gt, u32 w0, u32 w1) {
  struct ucode *k = uc_of(c, gt)->ucode;
  for (enum engine e = 0; e < ENGINES; e++)
    if (ENGINE[e].irq_class == FIELD(w1, 15, 13) && ENGINE[e].irq_instance == FIELD(w1, 12, 7)) engine_fault_over(c, e, (w0 & 2) != 0);
  // It hears that it was, too: for render and compute that's when it takes their fault for done. (That the words are the same is a guess: it
  // looks at bits 4:1 of the first, which are 0 if there's a page now, at the ASID and the engine's class.)
  const u32 w[2] = {w0, w1};
  // As long as it takes one for unanswered it gives nobody else a turn on the engine. After a "no" the context's error comes (guc_context_error()).
  if (k != NULL && k->runs) memory_tells(k, ANSWER_QUEUE, w, sizeof w, ANSWERS);
}

/**
 * Contexts' catastrophic (CAT) errors, which it tells the host of at once (6000): line 30, c5f4's bit 2. How many there are is in c57c's 1:0, whose
 * bit 8 says that there are any, and bit 16, which it sets at its start, that it wants to hear. Of each it reads c5d8, the error's type, which is the
 * host's second word if that has opted in (4001), and then c578, the context's number; after the last it writes 1 to c57c's bit 24.
 * Linux says that Xe2's cards give a type and that only Intel's own specification has what they mean (bspec 54047, 72187), so here it's Linux's
 * word for none (XE_GUC_CAT_ERR_TYPE_INVALID). That reading c578 takes one away is a guess: it has read all before it writes c57c.
 */
enum { LOST_LINE = 30, LOST_CAUSE = BIT(2), LOST = 0xc57c, LOST_TYPE = 0xc5d8, LOST_CONTEXT = 0xc578, LOST_ANY = BIT(8), LOST_WANTED = BIT(16) };
static void lost_line(struct ucode *k) { xt_interrupt(k->x, LOST_LINE, k->lost_n != 0 && (k->others[LOST / 4] & LOST_WANTED)); }
static u32 lost_take(struct ucode *k) {
  if (k->lost_n == 0) return 0;
  const u32 v = k->lost[0];
  memmove(k->lost, k->lost + 1, --k->lost_n * sizeof *k->lost);
  lost_line(k);
  return v;
}
void guc_context_error(struct card *c, enum engine e, u64 descriptor) {
  struct ucode *k = uc_of(c, ENGINE[e].domain >= MEDIA)->ucode;
  if (k == NULL || !k->runs || k->lost_n == COUNT(k->lost)) return;
  k->lost[k->lost_n++] = number(descriptor);
  lost_line(k);
}

static u32 register_is(struct ucode *k, u32 at) {
  struct card *c = k->u->c;
  struct reg *r = reg_find(c, bar(k->u, at));
  for (u32 q = 0; q < COUNT(QUEUES); q++) {
    if (at == QUEUES[q].count) return k->from[q].n / 2;
    if (at == QUEUES[q].port) return queue_take(k, q);
  }
  if (guc_irq_has(at)) return guc_irq_read(&k->irq, at);
  if (at == ENGINES_CAUSE) {
    u32 v = k->others[at / 4];
    k->others[at / 4] = 0;
    for (u32 q = 0; q < COUNT(QUEUES); q++) v |= k->from[q].n != 0 ? BIT(24 + q) : 0;
    return v;
  }
  if (at == MEMORY_CAUSE) return k->others[at / 4] | (k->others[MEMORY / 4] != 0 ? BIT(13) : 0) | (k->lost_n != 0 ? LOST_CAUSE : 0);
  if (at == LOST && k->lost_n != 0) return k->others[at / 4] | LOST_ANY | (k->lost_n < 3 ? k->lost_n : 3);
  if (at == LOST_TYPE && k->lost_n != 0) return 0xdeadbeef;
  if (at == LOST_CONTEXT && k->lost_n != 0) return lost_take(k);
  if (r == NULL || at == WHY) return k->others[at / 4];
  return reg_of_guc_read(c, r);
}
/** --guc-accesses: one of its accesses to a register, or by the GGTT; the same again is only counted. */
static void seen(struct ucode *k, bool write, const char *what, u32 at, u32 bytes, u32 v) {
  static FILE *f;
  static u32 last[5], again;
  struct card *c = k->u->c;
  if (c->o.guc_accesses == NULL) return;
  if (f == NULL && (f = fopen(c->o.guc_accesses, "w")) == NULL) {
    say(c, NOTE, "%s can't be written, so nobody's told what GuC reads and writes", c->o.guc_accesses);
    c->o.guc_accesses = NULL;
    return;
  }
  const u32 now[5] = {(u32)k->u->gt << 1 | write, at, bytes, v, what != NULL};
  if (memcmp(now, last, sizeof now) == 0) {
    again++;
    return;
  }
  if (again != 0) fprintf(f, "             (and %u times more)\n", again);
  again = 0;
  memcpy(last, now, sizeof now);
  fprintf(f, "%12.6f GT%d %s %s%06x %0*x%s%s\n", (double)now_ns(c) / 1e9, k->u->gt, write ? "writes" : "reads ",
          what == NULL ? "memory " : "", at, (int)bytes * 2, v, what != NULL && *what ? " " : "", what != NULL ? what : "");
  fflush(f);
}
static const char *register_name(const struct ucode *k, u32 at) {
  const struct reg *r = reg_find(k->u->c, bar(k->u, at));
  return r != NULL ? r->name : "";
}
static u32 register_read(struct ucode *k, u32 at) {
  const u32 v = register_is(k, at);
  seen(k, false, register_name(k, at), at, 4, v);
  return v;
}
static void register_write(struct ucode *k, u32 at, u32 v) {
  seen(k, true, register_name(k, at), at, 4, v);
  struct uc *u = k->u;
  struct card *c = u->c;
  if (guc_irq_has(at)) {
    guc_irq_write(&k->irq, at, v);
    return lines(k);
  }
  if (at == MEMORY) {
    k->others[at / 4] &= ~v;
    xt_interrupt(k->x, MEMORY_LINE, k->others[at / 4] != 0);
    return;
  }
  if (at == LOST) {
    k->others[at / 4] = v & LOST_WANTED;
    return lost_line(k);
  }
  if (at == TIMER) timer_set(k, v);
  if (at == CAUSE) {
    // What's written as 1 is taken back.
    k->others[at / 4] &= ~v;
    xt_interrupt(k->x, HOST_LINE, k->others[at / 4] != 0);
    return;
  }
  if (at >= 0xc514 && at <= 0xc530) {
    k->others[at / 4] &= ~v;
    xt_interrupt(k->x, 4 + (0xc530 - at) / 4, k->others[at / 4] != 0);
    return;
  }
  if (at == WHY) {
    k->others[at / 4] = (k->others[at / 4] & ~(v >> 16)) | (v & v >> 16);
    return;
  }
  if (at == 0xc000) {
    // (Its upper half's bit 31 is what a real one has once the boot ROM is done.)
    // That there's no table of the hardware isn't an error to tell the host: it gets one (ucode_rung), and Linux takes
    // the word for a failure if it looks right then.
    if ((v >> 8 & 0xff) == KERNEL_HWCONFIG_ERROR) v ^= (KERNEL_HWCONFIG_ERROR ^ KERNEL_HWCONFIG_DONE) << 8;
    const bool ran = u->running;
    uc_status(u, ROM_PROD_KEY, v >> 8 & 0xff, (v & 0xffff0000) | BIT(31));
    u->running = (v >> 8 & 0xff) == KERNEL_READY;
    if (u->running && !ran) say(c, NOTE, "%s's own code runs, after %llu instructions", uc_name(u), (unsigned long long)k->x->done);
    return;
  }
  if (at == INTERRUPTS) {
    irq_raise(c, u->source, v & 0xffff);
    return;
  }
  // HUC_KERNEL_LOAD_INFO: that it's authenticated is GuC's to say.
  if (at == 0xc1dc && u->gt == 1) u->huc_good = v & 1;
  struct reg *r = reg_find(c, bar(u, at));
  if (r != NULL) reg_of_guc_write(c, r, v);
  else k->others[at / 4] = v;
}

static bool load(void *arg, u32 at, u32 n, u32 *v) {
  struct ucode *k = arg;
  if (at >= REGISTERS) {
    *v = register_read(k, (at - REGISTERS) & ~3u) >> at % 4 * 8 & (n == 4 ? ONES : BIT(n * 8) - 1);
    return true;
  }
  if (at < WOPCM_AT) {
    const u32 w = at & ~3u, is = w == ROM_WAY ? ROM_TABLE : w > ROM_TABLE && w < ROM_TABLE + 16 ? ROM_CODE + w - ROM_TABLE : 0;
    *v = is >> at % 4 * 8 & (n == 4 ? ONES : BIT(n * 8) - 1);
    return true;
  }
  const bool ok = ggtt_read(k->u->c, at, v, n, uc_name(k->u));
  seen(k, false, NULL, at, n, *v);
  return ok;
}
static bool store(void *arg, u32 at, u32 n, u32 v) {
  struct ucode *k = arg;
  if (at >= REGISTERS) {
    const u32 r = (at - REGISTERS) & ~3u, shift = at % 4 * 8, mask = n == 4 ? ONES : (BIT(n * 8) - 1) << shift;
    register_write(k, r, n == 4 ? v : (register_read(k, r) & ~mask) | (v << shift & mask));
    return true;
  }
  if (at < WOPCM_AT) return false;
  seen(k, true, NULL, at, n, v);
  return ggtt_write(k->u->c, at, &v, n, uc_name(k->u));
}

/** Its own memory at an address it gives the boot ROM; NULL, and said, if there isn't as much. */
static void *own_memory(struct ucode *k, u32 at, u32 n) {
  if (at >= WOPCM_AT && at % 4 == 0 && at - WOPCM_AT <= k->wopcm_bytes - n) return k->wopcm + at - WOPCM_AT;
  say(k->u->c, UNKNOWN, "%s gives a function of its boot ROM's %x, which isn't in its own memory", uc_name(k->u), at);
  return NULL;
}
static bool rom_call(void *arg, u32 at) {
  struct ucode *k = arg;
  struct uc *u = k->u;
  u32 *const a = k->x->a;
  switch (at) {
  case ROM_CODE + 3 * 4: a[2] = KEY_BYTES; return true;
  case ROM_CODE + 1 * 4: {
    const u8 *key = own_memory(k, a[2], KEY_BYTES + 4), *signature = own_memory(k, a[3], KEY_BYTES);
    u8 *to = own_memory(k, a[4], KEY_BYTES), opened[KEY_BYTES];
    u32 exponent;
    if (key == NULL || signature == NULL || to == NULL) break;
    memcpy(&exponent, key + KEY_BYTES, 4);
    // (If it's none of that key's, that's zeroes, which are no hash's.)
    rsa_open(key, exponent, signature, opened);
    memcpy(to, opened, KEY_BYTES);
    xt_changed(k->x, a[4], KEY_BYTES);
    break;
  }
  case ROM_CODE + 2 * 4: {
    const u8 *hash = own_memory(k, a[2], 48), *opened = own_memory(k, a[3], KEY_BYTES);
    u32 *good = own_memory(k, a[4], 4);
    if (hash == NULL || opened == NULL || good == NULL) break;
    *good = pss_right(opened, hash);
    xt_changed(k->x, a[4], 4);
    if (*good) say(u->c, NOTE, "HuC's signature is right, by the key %s has for it: HuC is authenticated", u->who);
    else
      say(u->c, WRONG, "HuC's signature isn't what was moved to WOPCM signed with Intel's key: %s doesn't authenticate it, and "
          "HUC_KERNEL_LOAD_INFO stays 0. It's the %d bytes after the code in the file (xe_huc.c xe_huc_auth)", u->who, KEY_BYTES);
    break;
  }
  default: return false;
  }
  a[2] = ROM_SUCCESS;
  return true;
}

/**
 * --guc-log: what it has written to its log since the last time. Its first page has the events' state (guc_log.c): at 3
 * how far it has written, at 6 where the end is that it goes on from the start at. An event is five words.
 */
static void log_told(struct ucode *k) {
  enum { WRITTEN = 3, SIZE = 4, WRAP = 6, EVENT_BYTES = 20 };
  struct uc *u = k->u;
  u32 state[9], w[EVENT_BYTES / 4];
  if (k->log == 0 || !ggtt_look(u->c, k->log, state, sizeof state)) return;
  // (All of it is in the guest's memory, who may have written anything there.)
  const u32 written = state[WRITTEN], wrap = state[WRAP];
  if (wrap == 0 || wrap > state[SIZE] || state[SIZE] > 16 * MIB || wrap % EVENT_BYTES != 0 || written % EVENT_BYTES != 0 || written > wrap) return;
  if (k->told > wrap) k->told = 0;
  while (k->told != written) {
    if (k->told == wrap) {
      k->told = 0;
      continue;
    }
    if (!ggtt_look(u->c, k->log + PAGE + k->told, w, sizeof w)) return;
    trace_guc_log(u->c, uc_name(u), w[0] | (u64)w[1] << 32, w[2], &w[3]);
    k->told += EVENT_BYTES;
  }
}

static void awaits_reset(struct card *c, void *arg) {}
/** A slice of both. */
static bool turn(struct card *c) {
  bool more = false;
  // While the host's card gets rid of what an engine had that was reset, no time passes for it: it waits for that some microseconds only.
  if (host_resets(c)) return later(c, 50 * US, awaits_reset, NULL), false;
  for (int gt = 0; gt < GUCS; gt++) {
    struct ucode *k = uc_of(c, gt)->ucode;
    if (k == NULL || !k->runs) continue;
    const u64 did = xt_run(k->x, SLICE);
    if (c->o.guc_log) log_told(k);
    if (k->x->stopped != NULL) {
      say(c, UNKNOWN, "%s's own code stops: %s", uc_name(k->u), k->x->stopped);
      k->runs = false;
      uc_dies(k->u, "its code can't go on");
    }
    more |= did == SLICE;
  }
  return more;
}

void ucode_new(struct uc *u) {
  if (u->gt == 0) work_add(u->c, turn);
  struct ucode *k = u->ucode = calloc(1, sizeof *k);
  k->u = u;
  k->x = xt_new(&XT_GUC, (struct xt_bus){load, store, k, rom_call}, true);
}
void ucode_loaded(struct uc *u, const u8 *image, u32 n) {
  struct ucode *k = u->ucode;
  const u32 bytes = u->wopcm_size & 0xfffff000;
  // (The boot ROM's check leaves 24 KiB for what's not the file's; here it begins 40 KiB in.)
  if (bytes < WOPCM_AT + KERNEL_AT + n) {
    say(u->c, UNKNOWN, "%s's part of WOPCM is %u bytes, too few for --ucode, which needs %u: what it does is done here in its place",
        uc_name(u), bytes, WOPCM_AT + KERNEL_AT + n);
    u->own = false;
    return;
  }
  if (k->wopcm != NULL) {
    xt_map(k->x, WOPCM_AT, k->wopcm_bytes, NULL, false);
    free(k->wopcm);
    free(k->others);
  }
  // Up to WOPCM's size as GuC counts it, from 0 on: what's above is the GGTT's.
  k->wopcm_bytes = bytes - WOPCM_AT;
  k->wopcm = aligned_alloc(PAGE, k->wopcm_bytes);
  memset(k->wopcm, 0, k->wopcm_bytes);
  memcpy(k->wopcm + KERNEL_AT, image, n);
  k->others = calloc(REGISTER_BYTES / 4, 4);
  k->runs = false;
}
void ucode_start(struct uc *u) {
  struct ucode *k = u->ucode;
  xt_map(k->x, WOPCM_AT, k->wopcm_bytes, k->wopcm, true);
  xt_reset(k->x, ENTRY);
  k->x->done = 0;
  k->others[WHY / 4] = 1;
  memset(k->from, 0, sizeof k->from);
  k->lost_n = 0;
  guc_irq_reset(&k->irq);
  timer_set(k, 0);
  const u32 log = uc_get(u, 0xc184); // GUC_CTL_LOG_PARAMS
  k->log = log & 1 ? log & 0xfffff000 : 0, k->told = 0;
  k->others[0xc008 / 4] = u->header[31] >> 16;
  u32 id, revision;
  config_read(u->c, 0, &id, 4);
  config_read(u->c, 8, &revision, 4);
  k->others[0x120014 / 4] = id & 0xffff0000;
  k->others[0x12001c / 4] = revision & 0xff;
  k->runs = true;
}
void ucode_reset(struct uc *u) {
  u->ucode->runs = false;
  timer_set(u->ucode, 0);
}
/**
 * A driver has GuC connect a doorbell with a context (order 0010: context, doorbell, its address on the bus, and in BAR 0), and GuC writes its
 * place to DOORBELLS + 8 * n, bit 0 for "it's there". That's how Intel's driver for Windows gives work: it reads the doorbell ten times for
 * each, whatever comes, and never writes it. So a read is taken for a ring. GuC hears of it by a line for each 32 of them, and a bit in c530 (0 to 31) down to c514. Linux has none of it.
 */
enum { DOORBELLS = 0x3ff000, DOORBELL_BYTES = 64 };
bool ucode_doorbell(struct card *c, u32 at) {
  for (int gt = 0; gt < 2; gt++) {
    struct ucode *k = uc_of(c, gt)->ucode;
    if (k == NULL || !k->runs) continue;
    for (u32 n = 0; n < 256; n++) {
      const u32 is = k->others[DOORBELLS / 4 + 2 * n];
      if (!(is & 1) || (is & ~(DOORBELL_BYTES - 1u)) != (at & ~(DOORBELL_BYTES - 1u))) continue;
      k->others[(0xc530 - n / 32 * 4) / 4] |= 1u << n % 32;
      xt_interrupt(k->x, 4 + n / 32, true);
      return true;
    }
  }
  return false;
}
void ucode_rung(struct uc *u) {
  struct ucode *k = u->ucode;
  if (!k->runs) return;
  // The hardware's table: it has it from the boot ROM, which isn't here. The one that's known is given in its place.
  if ((peek(u->c, u->sw_flag) & 0xf000ffff) == GET_HWCONFIG) {
    talk_look(u);
    return;
  }
  k->others[CAUSE / 4] |= 1;
  xt_interrupt(k->x, HOST_LINE, true);
}
