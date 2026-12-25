// The execution units' messages to memory: the quick ways (eu_mem_lanes.h)
// against the slow one (eu_mem.c), with messages made at random, most of which
// are where something ends: a page, a surface, the shared memory, all
// addresses. Registers, memory, faults and what's said have to be the same.
//
//   eu_mem            all of it
//   eu_mem N          with N messages at random (EU_SEED=N: others)
//   eu_mem speed      how long usual ones take
#include "../src/eu_mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

static int failures, checks;
/** All that was said since it was last emptied. */
static char said[4096];
void say(struct card *c, enum kind kind, const char *fmt, ...) {
  const size_t n = strlen(said);
  va_list args;
  va_start(args, fmt);
  vsnprintf(said + n, sizeof said - n, fmt, args);
  va_end(args);
}
_Noreturn void bug(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
  exit(3);
}
u64 now_ns(struct card *c) { return 1000; }

static u64 seed = 1;
static u32 any(u32 below) {
  seed = seed * 6364136223846793005ull + 1442695040888963407ull;
  return (u32)((seed >> 33) % below);
}
static u32 bits32(void) { return any(1u << 16) << 16 | any(1u << 16); }

// ---------------------------------------------------------------- memory

/** Pages, each of the host's memory by itself, so that whoever goes over the end of one is caught by the sanitizers (or finds another's bytes). */
enum { PAGES_THERE = 24, HERE = 0x40000000, LAST = 4, MIDDLE = 12 };
static struct one {
  u64 page;
  u8 *at;
  bool there, writable, null;
} memory[PAGES_THERE];
/** What its bytes are before each message, and after it was done the slow way. */
static u8 *before, *slowly;
static u8 *slm, *urb;
static u32 slm_bytes, urb_bytes;
/** Of the bytes that pages were asked for by, but for that of states: the first one in its page. */
static u32 lowest;
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  static u8 lost[PAGE], zeros[PAGE];
  va &= ADDRESS_BITS;
  if (va / PAGE != HERE / PAGE && va % PAGE < lowest) lowest = va % PAGE;
  *left = PAGE - va % PAGE;
  for (u32 n = 0; n < PAGES_THERE; n++) {
    const struct one *const p = &memory[n];
    if (p->page != va / PAGE) continue;
    if (!p->there || (write && !p->writable)) return NULL;
    if (!p->null) return p->at + va % PAGE;
    if (pat != NULL) *pat |= NULL_PAGE;
    return (write ? lost : zeros) + va % PAGE;
  }
  return NULL;
}
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault) {
  for (u64 done = 0, part; done < n; done += part) {
    const u8 *const p = space_at(c, s, va + done, &part, NULL, false, who);
    if (p == NULL) {
      *fault = va + done;
      return false;
    }
    if (part > n - done) part = n - done;
    memcpy((u8 *)to + done, p, part);
  }
  return true;
}
static void put32(u64 va, const void *from, u32 n) {
  u64 left;
  for (u32 k = 0; k < n; k += 4) memcpy(space_at(NULL, NULL, va + k, &left, NULL, true, ""), (const u8 *)from + k, 4);
}
/** Some in a row, some at the end of all addresses and at their beginning, and where 47 bits end; states and the binding table have the first. */
static void new_memory(void) {
  for (u32 n = 0; n < PAGES_THERE; n++) {
    struct one *const p = &memory[n];
    if (p->at == NULL) p->at = aligned_alloc(PAGE, PAGE);
    p->page = n < LAST ? (ADDRESS_BITS / PAGE - 1 + n) & (ADDRESS_BITS / PAGE) : n < 2 * LAST ? (1ull << 47) / PAGE - 2 + n - LAST : HERE / PAGE + n - 2 * LAST;
    const u32 how = n == 2 * LAST ? 0 : any(16);
    p->there = how != 1 && how != 2;
    p->writable = how != 3;
    p->null = how == 4;
    for (u32 k = 0; k < PAGE / 4; k++) ((u32 *)(void *)p->at)[k] = bits32();
  }
  free(slm);
  free(urb);
  slm_bytes = (1 + any(4)) * 256, urb_bytes = (1 + any(4)) * 64;
  slm = malloc(slm_bytes), urb = malloc(urb_bytes);
}
enum { STATES = HERE, TABLE = HERE + 0x800, SURFACES = 16 };
static u32 table[SURFACES];
/** An address that's likely to be where something ends. */
static u64 edge(void) {
  const u32 n = any(PAGES_THERE);
  const u64 page = memory[n].page * PAGE;
  const u32 how = any(4);
  return how == 0 ? page + any(PAGE) : how == 1 ? page + PAGE - any(40) : how == 2 ? page + any(40) : (page + any(PAGE)) & ~3ull;
}
/** Only for a surface. */
static void new_surfaces(void) {
  for (u32 n = 0; n < SURFACES; n++) {
    static const u8 TYPES[] = {4, 4, 4, 4, 4, 4, 6, 6, 7, 1};
    const u32 type = TYPES[any(sizeof TYPES)];
    const u64 at = any(8) == 0 ? ADDRESS_BITS - any(5000) : any(4) ? edge() & ~63ull : edge();
    const u32 bytes = any(8) == 0 ? any(1u << 31) : 1 + (any(3) == 0 ? any(40) : any(3 * PAGE)), last = bytes - 1;
    u32 w[16] = {type << 29};
    w[2] = (last & 127) | (last >> 7 & 0x3fff) << 16;
    w[3] = last >> 21 << 21;
    if (type != 4) w[3] = any(2) ? 1023 : last & 0x3ffff;
    w[8] = (u32)at, w[9] = (u32)(at >> 32);
    put32(STATES + n * 64, w, 64);
    table[n] = n * 64 | (any(4) == 0 ? any(64) : 0);
  }
  put32(TABLE, table, sizeof table);
}

// ------------------------------------------------------- one way and the other

static struct card card;
static const struct job job = {.who = "rcs0", .space = {.root = 1}};
/** The slow way, and what comes of it; and the quick one twice: with nothing that's known (anew), or with what's known from before, and with all of it. */
static void compare(const struct thread *t, struct step *s, u32 mask, bool anew) {
  static char slow_said[sizeof said];
  static struct thread a, b;
  struct step slow = *s;
  slow.said = 0;
  for (u32 n = 0; n < PAGES_THERE; n++) memcpy(before + n * PAGE, memory[n].at, PAGE);
  u8 slm_before[1024], urb_before[256], slm_after[1024], urb_after[256];
  memcpy(slm_before, slm, slm_bytes), memcpy(urb_before, urb, urb_bytes);
  a = *t;
  said[0] = 0;
  if (anew) eu_memory_forget();
  const bool good = eu_send(&card, &a, &slow, mask);
  memcpy(slow_said, said, sizeof said);
  for (u32 n = 0; n < PAGES_THERE; n++) memcpy(slowly + n * PAGE, memory[n].at, PAGE);
  memcpy(slm_after, slm, slm_bytes), memcpy(urb_after, urb, urb_bytes);
  for (u32 again = 0; again < 2; again++) {
    for (u32 n = 0; n < PAGES_THERE; n++) memcpy(memory[n].at, before + n * PAGE, PAGE);
    memcpy(slm, slm_before, slm_bytes), memcpy(urb, urb_before, urb_bytes);
    b = *t;
    said[0] = 0;
    s->said = 0;
    if (!again && anew) eu_memory_forget();
    const bool quickly = s->send(&card, &b, s, mask);
    const bool same = quickly == good && memcmp(&a, &b, sizeof a) == 0 && memcmp(slm, slm_after, slm_bytes) == 0 && memcmp(urb, urb_after, urb_bytes) == 0;
    const bool same_words = strcmp(said, slow_said) == 0;
    u32 page = PAGES_THERE;
    for (u32 n = 0; n < PAGES_THERE; n++)
      if (memcmp(memory[n].at, slowly + n * PAGE, PAGE) != 0) page = n;
    checks++;
    if (same && same_words && page == PAGES_THERE) continue;
    if (failures++ > 10) continue;
    char text[200];
    eu_text(&s->i, text, sizeof text);
    printf("eu_mem: %s, lanes %x%s: %s%s", text, mask, again ? ", again" : "", quickly == good ? "" : quickly ? "done, and slowly not; " : "not done, but slowly; ",
           same ? "" : "registers or shared memory are others; ");
    if (page != PAGES_THERE) printf("page %llx has other bytes; ", (unsigned long long)memory[page].page);
    if (!same_words) printf("it says \"%.300s\", not \"%.300s\"", said, slow_said);
    putchar('\n');
  }
}
static u32 of_kind[32], quick;
static void message(void) {
  static struct thread t;
  static const u8 OPS[] = {LOAD, LOAD, LOAD, LOAD, LOAD, STORE, STORE, STORE, LOAD_SOME, STORE_SOME};
  static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64}, ROOMS[8] = {1, 2, 4, 8, 4, 4, 4, 1};
  struct step s = {0};
  struct inst *const i = &s.i;
  const u32 op = any(3) == 0 ? ADD_ONE + any(A_XOR - ADD_ONE + 1) : any(200) == 0 ? any(64) : OPS[any(sizeof OPS)];
  const u32 where = any(8), sfid = where == 0 ? TO_SLM : where == 1 ? TO_URB : TO_UGM, how = sfid != TO_UGM && any(50) ? FLAT : any(4);
  const bool block = op < ADD_ONE && any(4) == 0, some = op == LOAD_SOME || op == STORE_SOME;
  const u32 kind = any(3) || op >= ADD_ONE ? 2 + (any(4) == 0) : any(8), vector = block ? any(8) : any(20) == 0 ? any(16) : some ? BIT(1 + any(4)) - 1 : any(any(4) ? 4 : 5);
  const u32 wide = how == FLAT && sfid == TO_UGM && any(3) ? 3 : any(40) == 0 ? any(4) : 2;
  i->op = OP_SEND, i->form = FORM_SEND, i->bytes = 16, i->sources = 2;
  i->lanes = block && any(50) ? 1 : (u8[]){1, 8, 16, 16, 16, 16, 32, 32}[any(8)];
  i->function = (u8)sfid;
  i->bindless = sfid == TO_UGM;
  s.all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  // As many registers as there have to be, but now and then.
  const u32 many = some ? (u32)__builtin_popcount(vector & 15) : NUMBERS[vector & 7], room = ROOMS[kind];
  const u32 slots = i->lanes > 16 ? 32 : i->lanes <= 8 && any(3) == 0 ? 8 : 16, each = (slots * room + 63) / 64;
  const u32 numbers = block && !some ? (many * room + 63) / 64 : op >= ADD_ONE ? each : many * each;
  u32 from0 = block && !some ? 1 : (slots * (1u << wide) + 63) / 64, from1 = op == STORE || op == STORE_SOME ? numbers : op >= A_STORE ? each * 2 : 0;
  u32 back = op == STORE || op == STORE_SOME || (op >= ADD_ONE && any(3) == 0) ? 0 : numbers;
  if (op >= A_STORE && op != A_SWAP_IF && op != A_FSWAP_IF && any(2)) from1 = each;
  if (any(40) == 0) from0 = any(5);
  if (any(40) == 0) from1 = any(9);
  if (any(40) == 0) back = any(9);
  if (back > 31) back = 31;
  if (from1 > 31) from1 = 31;
  i->descriptor = op | wide << 7 | kind << 9 | (some ? (vector & 15) << 12 : (vector & 7) << 12 | (u32)block << 15) | back << 20 | from0 << 25 | how << 29;
  i->second_length = (u8)from1;
  i->src[0].file = GRF, i->src[0].nr = (u8)(10 + any(4));
  i->src[1].file = from1 != 0 ? GRF : ARF, i->src[1].nr = (u8)(from1 != 0 ? 40 + any(4) : 0);
  // (An answer often lies where the message was.)
  i->dst.file = back != 0 ? GRF : ARF, i->dst.nr = (u8)(back == 0 ? 0 : any(3) == 0 ? 10 + any(4) : any(3) == 0 && from1 != 0 ? 40 + any(6) : 90);

  // Where it goes: a surface, and what's added.
  const i32 more = any(2) ? 0 : any(3) ? ((i32)any(64) - 32) * 4 : (i32)any(4096) - 2048;
  const u32 surface = any(SURFACES);
  t.general = any(4) ? 0 : any(2) ? edge() : (u64)bits32() << 32 | bits32();
  if (how == FLAT) i->extended = (u32)more << 12;
  else if (how == SLOT) i->extended = (any(6) == 0 ? STATELESS : any(30) == 0 ? any(255) : surface) << 24 | ((u32)more & 4095) << 12;
  else {
    i->extra = ((u32)more >> 4 & 0x1fff) << 19 | ((u32)more & 15) << 12;
    i->extended = surface * 64;
    if (any(2)) {
      i->extended_in_a0 = true;
      i->extended_from = (u8)(any(8) * 4);
      memcpy(t.arf + ADDRESS + i->extended_from, &i->extended, 4);
      i->extended = 0;
    }
  }
  if (any(100) == 0) i->descriptor_in_a0 = true, memcpy(t.arf + ADDRESS, &i->descriptor, 4);

  // Its addresses: near each other, or not; most are multiples of what's asked for.
  t.grfs = any(2) ? 128 : 256;
  for (u32 k = 0; k < 60 * 16; k++) ((u32 *)(void *)t.grf)[k] = any(8) == 0 ? any(3) : any(3) ? 0x3f000000 + any(0x1000000) : bits32();
  const u32 shape = any(6), stride = any(2) ? 4 * (1 + any(6)) : 1 + any(64), align = any(6) == 0 ? 1 : any(2) ? 4 : 8;
  const bool offsets = how != FLAT && !(how == SLOT && i->extended >> 24 == STATELESS);
  const u64 first = sfid != TO_UGM ? any(any(2) ? 64 : 1024) | (any(4) == 0 ? BIT(28) : 0) : offsets ? any(any(2) ? 64 : 2 * PAGE) : edge();
  for (u32 n = 0; n < 32; n++) {
    u64 at = shape == 0 || (shape == 1 && any(12)) ? first + n * stride : shape == 2 ? first + any(64) * 4 : shape == 3 ? first + any(3) * PAGE + any(64) : first;
    if (shape == 4 && sfid == TO_UGM && any(3) == 0) at = offsets ? any(4 * PAGE) : edge();
    if (shape != 5 && any(200) == 0) at = (u64)bits32() << 32 | bits32();
    at = at / align * align - (any(4) ? (u64)(i64)more : 0);
    if (wide == 3 && any(200) == 0) at |= 0xffff000000000000ull;
    u8 *const to = registers(&t) + i->src[0].nr * 64;
    if (wide == 3) memcpy(to + n * 8, &at, 8);
    else memcpy(to + n * 4, &at, 4);
  }
  t.job = &job;
  t.number = any(4);
  t.surfaces = t.bindless = STATES;
  t.binding_table = TABLE;
  t.slm = any(50) ? slm : NULL, t.slm_bytes = slm_bytes;
  t.urb_bytes = any(50) ? urb : NULL, t.urb_size = urb_bytes;
  t.faulted = false;
  const u32 mask = (any(2) ? ONES : any(3) ? bits32() : BIT(any(i->lanes))) & s.all;
  if (mask == 0) return;

  // For any CPU, or for this one.
  struct sending m;
  if (!eu_memory_of(i, t.grfs, &m)) return;
  s.send = eu_memory_any(&m);
#ifdef __x86_64__
  if (__builtin_cpu_supports("x86-64-v3") && any(4)) s.send = eu_memory_v3(&m);
#endif
  s.sending = &m;
  quick++;
  of_kind[op & 31]++;
  compare(&t, &s, mask, true);
  // The same instruction, by a thread that has other surfaces; and after they've changed.
  if (any(4) != 0) return;
  const u32 what = any(4);
  if (what == 0) t.number += 1 + any(3);
  else if (what == 1) t.binding_table += 4;
  else if (what == 2) t.surfaces += 64;
  else t.bindless += 64;
  compare(&t, &s, mask, false);
  new_surfaces();
  compare(&t, &s, mask, true);
}
static void both_ways(u32 many) {
  for (u32 n = 0; n < many; n++) {
    if (n % 256 == 0) {
      new_memory();
      new_surfaces();
    }
    message();
  }
  if (quick < many / 3) printf("eu_mem: only %u of %u messages were done the quick way\n", quick, many), failures++;
  for (u32 op = 0; op <= A_XOR; op++)
    if (of_kind[op] == 0 && op != 1 && op != 5 && op != LOAD_BLOCK && op != STORE_BLOCK) printf("eu_mem: operation %u was never done the quick way\n", op), failures++;
}

// -------------------------------------------------------------- usual ones

static const struct {
  const char *what;
  u32 op, sfid, how, wide, kind, vector, block, lanes, mask, pages;
} ALL[] = {
    {"load one of 32 bits, surface", LOAD, TO_UGM, SLOT, 2, 2, 0, 0, 16, 0xffff, 1},
    {"load four of 32 bits, surface", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0xffff, 1},
    {"the same, half of the lanes", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0x5b3a, 1},
    {"the same, one lane", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0x0010, 1},
    {"the same, two pages", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0xffff, 2},
    {"the same, eight pages", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0xffff, 8},
    {"the same, all at one place", LOAD, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0xffff, 0},
    {"load three of 32 bits, surface", LOAD, TO_UGM, SLOT, 2, 2, 2, 0, 16, 0xffff, 1},
    {"load four of 32 bits, flat", LOAD, TO_UGM, FLAT, 3, 2, 3, 0, 16, 0xffff, 1},
    {"load one of 32 bits, 32 lanes", LOAD, TO_UGM, BINDLESS, 2, 2, 0, 0, 32, ONES, 1},
    {"load one of 64 bits, flat", LOAD, TO_UGM, FLAT, 3, 3, 0, 0, 16, 0xffff, 1},
    {"load a byte, surface", LOAD, TO_UGM, SLOT, 2, 4, 0, 0, 16, 0xffff, 1},
    {"store one of 32 bits, surface", STORE, TO_UGM, SLOT, 2, 2, 0, 0, 16, 0xffff, 1},
    {"store four of 32 bits, surface", STORE, TO_UGM, SLOT, 2, 2, 3, 0, 16, 0xffff, 1},
    {"a block of 64 bytes, surface", LOAD, TO_UGM, SLOT, 2, 2, 5, 1, 1, 1, 1},
    {"a block of 256 bytes, flat", LOAD, TO_UGM, FLAT, 3, 2, 7, 1, 1, 1, 1},
    {"load one of 32 bits, shared", LOAD, TO_SLM, FLAT, 2, 2, 0, 0, 16, 0xffff, 1},
    {"add to one, surface", A_ADD, TO_UGM, SLOT, 2, 2, 0, 0, 16, 0xffff, 1},
    {"add to one, shared", A_ADD, TO_SLM, FLAT, 2, 2, 0, 0, 16, 0xffff, 1},
    {"the least of two, surface", A_UMIN, TO_UGM, SLOT, 2, 2, 0, 0, 16, 0xffff, 1},
};
/** A page of memory at HERE + PAGE and those after it, and a buffer of it. */
static void usual_memory(struct thread *t) {
  new_memory();
  for (u32 n = 0; n < PAGES_THERE; n++) memory[n].there = memory[n].writable = true, memory[n].null = false;
  u32 w[16] = {4u << 29, 0, 127 | 255 << 16};
  w[8] = HERE + PAGE;
  put32(STATES, w, 64);
  put32(TABLE, &(u32){0}, 4);
  t->job = &job;
  t->grfs = 128;
  t->surfaces = t->bindless = STATES, t->binding_table = TABLE;
  t->slm = calloc(1, PAGE), t->slm_bytes = PAGE;
}
/** One of them, `from` bytes into its pages. */
static void usual(struct step *s, struct thread *t, u32 k, u32 from) {
  struct inst *const i = &s->i;
  const bool store = ALL[k].op == STORE;
  const u32 numbers = ALL[k].block ? ALL[k].vector == 7 ? 4 : 1 : (ALL[k].vector + 1) * (ALL[k].lanes / 16) * (ALL[k].kind == 3 ? 2 : 1);
  i->op = OP_SEND, i->form = FORM_SEND, i->bytes = 16, i->sources = 2, i->lanes = (u8)ALL[k].lanes, i->function = (u8)ALL[k].sfid, i->bindless = ALL[k].sfid == TO_UGM;
  i->descriptor = ALL[k].op | ALL[k].wide << 7 | ALL[k].kind << 9 | ALL[k].vector << 12 | ALL[k].block << 15 | (store ? 0 : numbers) << 20 |
                  (ALL[k].block ? 1 : ALL[k].lanes / 16 * (ALL[k].wide == 3 ? 2 : 1)) << 25 | ALL[k].how << 29;
  i->second_length = (u8)(store ? numbers : ALL[k].op >= ADD_ONE ? 1 : 0);
  i->src[0].file = i->src[1].file = i->dst.file = GRF;
  i->src[0].nr = 10, i->src[1].nr = 20, i->dst.nr = 30;
  s->send = eu_send;
  eu_memory_ready(s, 128);
  for (u32 n = 0; n < 32; n++) {
    const u64 at = (ALL[k].how == FLAT && ALL[k].sfid == TO_UGM ? HERE + PAGE : 0) + from + (ALL[k].pages != 0 ? (n * 7 % 32) * 32 + n % ALL[k].pages * PAGE : 64);
    memcpy(registers(t) + 640 + n * (ALL[k].wide == 3 ? 8 : 4), &at, ALL[k].wide == 3 ? 8 : 4);
  }
  memset(t->grf[20], 0, 640);
}
/** Pages are asked for by bytes that are used: of what's before them in a page nothing is to be noted, or told, as if it were read or written. */
static void bytes_used(void) {
  static struct thread t;
  usual_memory(&t);
  for (u32 k = 0; k < COUNT(ALL); k++)
    for (u32 way = 0; way < 2 && ALL[k].sfid == TO_UGM; way++) {
      struct step s = {0};
      usual(&s, &t, k, 2048);
      eu_memory_forget();
      lowest = PAGE;
      const bool good = (way ? eu_send : s.send)(&card, &t, &s, ALL[k].mask);
      checks++;
      if (good && lowest >= 2048 && lowest < PAGE) continue;
      printf("eu_mem: %s%s, from byte 2048 of pages on: it asks for byte %u\n", ALL[k].what, way ? ", the slow way" : "", lowest);
      failures++;
    }
}

// ------------------------------------------------------------------- speed

static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
/** What the host does by itself: instructions and cycles of this thread, or -1. */
static int counter(u64 what) {
#ifdef __linux__
  struct perf_event_attr a = {.type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = what, .exclude_kernel = 1, .exclude_hv = 1};
  return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
#else
  return -1;
#endif
}
static u64 counted(int fd) {
  u64 v = 0;
  return fd >= 0 && read(fd, &v, 8) == 8 ? v : 0;
}
static void speed(void) {
  static struct thread t;
  usual_memory(&t);
  const int instructions = counter(PERF_COUNT_HW_INSTRUCTIONS), cycles = counter(PERF_COUNT_HW_CPU_CYCLES);
  printf("%-34s %9s %9s %9s %9s\n", "a message", "slow, ns", "quick, ns", "cycles", "instr.");
  for (u32 k = 0; k < COUNT(ALL); k++) {
    struct step s = {0};
    usual(&s, &t, k, 0);
    if (s.send == eu_send) printf("(there's no quick way)\n");
    double best[2] = {1, 1};
    u64 least = ~0ull, done = 0;
    for (u32 way = 0; way < 2; way++, least = way < 2 ? ~0ull : least)
      for (u32 round = 0; round < 200; round++) {
        send_fn *const f = way ? s.send : eu_send;
        const u64 had = counted(instructions), at = counted(cycles);
        const double from = seconds();
        for (u32 n = 0; n < 1000; n++)
          if (!f(&card, &t, &s, ALL[k].mask)) bug("%s: %s", ALL[k].what, said);
        const double each = (seconds() - from) / 1000;
        const u64 took = counted(cycles) - at;
        if (each < best[way]) best[way] = each;
        if (took < least) least = took, done = counted(instructions) - had;
      }
    printf("%-34s %9.1f %9.1f %9.0f %9.0f\n", ALL[k].what, best[0] * 1e9, best[1] * 1e9, (double)least / 1000, (double)done / 1000);
  }
}

int main(int n, char **args) {
  before = malloc(PAGES_THERE * PAGE), slowly = malloc(PAGES_THERE * PAGE);
  eu_new(&card);
  eu_memory_for(&card, &job.space, 1);
  if (getenv("EU_SEED") != NULL) seed = (u64)atol(getenv("EU_SEED")) + 1;
  if (n > 1 && strcmp(args[1], "speed") == 0) {
    speed();
    return 0;
  }
  bytes_used();
  both_ways(n > 1 ? (u32)atol(args[1]) : 100000);
  printf("eu_mem: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
