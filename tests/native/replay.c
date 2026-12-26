// Batches that --record wrote (their form is in tests/render_replay.c),
// carried out by a real card of this architecture, or by this one with Linux
// on it (tests/linux.sh, test=native): is memory as it should be afterwards?
//
//   native_replay [OPTION]... FILE...
//     -d PATH   the card (/dev/dri/renderD128)
//     -v        its memory is video memory; it's the machine's otherwise
//     -s        what's nowhere stays nowhere: a batch that comes there is given up
//     -n TIMES  each so many times, for how long it takes; memory is as it was before each
//     -w        where it stops: after each of the commands ahead of the batch, that say again what the context had been told, the card
//               waits until all's quiet and writes how far it came
//     -o FOLDER what there is afterwards, a file each: the pieces that may be written, as render_replay's OUT has them
//     -t        no FILE: mappings, batches that never end and such that write where nothing is; only in the VM
//     --my-card outside a VM, too: what's run is on the computer's own card then
#include "../../src/native.h"
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE 4096ull
/** Where nothing of a file's is: the recorder's own commands are at 5b5800000000. */
#define FENCE 0x5b5a00000000ull
/** The commands with -w, and where the card writes how far it is; and up to where nothing of a file's is. */
#define WALK (FENCE + 16 * NATIVE_PAGES)
#define STEPS (WALK + 8 * NATIVE_PAGES)
#define OURS_END (FENCE + 32 * NATIVE_PAGES)
#define MOST 10000000000ll

struct piece {
  u64 va, size, flags;
  const u8 *was;
};
struct after {
  u64 va, size;
  const u8 *is;
};
/** 64 KiB that something of the file's is in. */
struct part {
  u64 va, at;
};
struct recording {
  u8 *file;
  bool compute;
  u64 batch, pieces, afters, parts;
  struct piece *piece;
  struct after *after;
  struct part *part;
};
static struct native card;
/** Some of a buffer, at an address. */
static struct native_piece some(const struct native_buffer *b, u64 from, u64 va, u64 bytes) {
  return (struct native_piece){NATIVE_BUFFER, b->cards ? NATIVE_PLAIN : NATIVE_SNOOPED, false, b->handle, from, va, bytes};
}
static bool cards, strict, walks;

static _Noreturn void fail(const char *what, const char *why) {
  fprintf(stderr, "native: %s: %s\n", what, why);
  exit(2);
}
static void *memory(u64 n, u64 size) {
  void *p = calloc(n + 1, size);
  if (p == NULL) fail("memory", strerror(errno));
  return p;
}

// ------------------------------------------------------------------- files

struct reader {
  const u8 *at, *end;
  const char *name;
};
static const u8 *take(struct reader *r, u64 n) {
  if (n > (u64)(r->end - r->at)) fail(r->name, "it's cut off, or isn't a recording");
  const u8 *p = r->at;
  r->at += n;
  return p;
}
static u64 word(struct reader *r) {
  u64 w;
  memcpy(&w, take(r, 8), 8);
  return w;
}
static int by_va(const void *a, const void *b) {
  const u64 x = ((const struct part *)a)->va, y = ((const struct part *)b)->va;
  return x < y ? -1 : x > y;
}
/**
 * This card never looks at the coarse picture real ones have of a depth buffer (HiZ), and so it's not in a file: what a real one found in its
 * place would have it leave out what's to be seen. Depth buffers are used without.
 */
static void without_hiz(struct recording *r) {
  for (u64 i = 0; i < r->pieces; i++)
    for (u64 k = 0; r->piece[i].was != NULL && k + 8 <= r->piece[i].size; k += 4) {
      u32 w[2];
      memcpy(w, r->piece[i].was + k, 8);
      if (w[0] != 0x78050006 || !(w[1] & 1 << 22)) continue;
      w[1] &= ~(1u << 22);
      memcpy(r->file + (r->piece[i].was + k - r->file), w, 8);
    }
}
static void load(struct recording *r, const char *name) {
  *r = (struct recording){0};
  FILE *f = fopen(name, "rb");
  struct stat s;
  if (f == NULL || fstat(fileno(f), &s) != 0) fail(name, strerror(errno));
  r->file = memory((u64)s.st_size, 1);
  if (fread(r->file, 1, (size_t)s.st_size, f) != (size_t)s.st_size) fail(name, "it can't be read");
  fclose(f);
  struct reader in = {r->file, r->file + s.st_size, name};
  const u8 *kind = take(&in, 8);
  r->compute = memcmp(kind, "B580comp", 8) == 0;
  if (!r->compute && memcmp(kind, "B580draw", 8) != 0) fail(name, "it isn't a recording");
  r->batch = word(&in);
  r->pieces = word(&in);
  if (r->pieces > 1000000) fail(name, "it isn't a recording");
  r->piece = memory(r->pieces, sizeof *r->piece);
  u64 most = 0;
  for (u64 i = 0; i < r->pieces; i++) {
    struct piece *p = &r->piece[i];
    p->va = word(&in), p->size = word(&in), p->flags = word(&in);
    if (p->va % PAGE != 0 || p->size == 0 || p->size % PAGE != 0 || p->size > 1ull << 34 || p->va >> 48 != 0) fail(name, "it has memory where none can be");
    if (p->va < OURS_END && p->va + p->size > FENCE) fail(name, "it has memory where ours goes");
    most += (p->va + p->size + NATIVE_PAGES - 1) / NATIVE_PAGES - p->va / NATIVE_PAGES;
  }
  for (u64 i = 0; i < r->pieces; i++) r->piece[i].was = r->piece[i].flags & 2 ? NULL : take(&in, r->piece[i].size);
  if (in.at != in.end) {
    r->afters = word(&in);
    if (r->afters > 10000000) fail(name, "it isn't a recording");
    r->after = memory(r->afters, sizeof *r->after);
    for (u64 i = 0; i < r->afters; i++) r->after[i].va = word(&in), r->after[i].size = word(&in);
    for (u64 i = 0; i < r->afters; i++) r->after[i].is = take(&in, r->after[i].size);
  }
  without_hiz(r);
  // What's mapped is 64 KiB at a time, each once.
  r->part = memory(most, sizeof *r->part);
  u64 n = 0;
  for (u64 i = 0; i < r->pieces; i++)
    for (u64 va = r->piece[i].va & ~(NATIVE_PAGES - 1); va < r->piece[i].va + r->piece[i].size; va += NATIVE_PAGES) r->part[n++].va = va;
  qsort(r->part, n, sizeof *r->part, by_va);
  for (u64 i = 0; i < n; i++)
    if (r->parts == 0 || r->part[r->parts - 1].va != r->part[i].va) r->part[r->parts] = (struct part){r->part[i].va, r->parts * NATIVE_PAGES}, r->parts++;
}
static void unload(struct recording *r) {
  free(r->file);
  free(r->piece);
  free(r->after);
  free(r->part);
}
/** Where the CPU has it: up to the end of its 64 KiB. NULL: it isn't there. */
static u8 *at(const struct recording *r, const struct native_buffer *b, u64 va) {
  const struct part key = {.va = va & ~(NATIVE_PAGES - 1)}, *p = bsearch(&key, r->part, r->parts, sizeof key, by_va);
  return p == NULL ? NULL : b->cpu + p->at + va % NATIVE_PAGES;
}

// ----------------------------------------------------------------- one file

static void put(const struct recording *r, struct native_buffer *b, bool all) {
  for (u64 i = 0; i < r->pieces; i++) {
    const struct piece *p = &r->piece[i];
    if (!all && !(p->flags & 1)) continue;
    for (u64 k = 0; k < p->size; k += PAGE) {
      u8 *to = at(r, b, p->va + k);
      if (p->was != NULL) memcpy(to, p->was + k, PAGE);
      else memset(to, 0, PAGE);
    }
  }
}
struct off {
  u64 all, off, far, elsewhere;
};
/** `expected`: a page as it should be; NULL: nothing but 0. */
static void differ(struct off *o, const u8 *is, const u8 *expected, bool elsewhere) {
  static const u8 nothing[PAGE];
  if (expected == NULL) expected = nothing;
  if (memcmp(is, expected, PAGE) == 0) return;
  for (u32 k = 0; k < PAGE; k++) {
    const int d = is[k] - expected[k];
    const bool far = d > 1 || d < -1;
    // (What was drawn as it had been isn't in the file as something new, and a card that rounds otherwise has it off by one then.)
    if (elsewhere && far) o->elsewhere++;
    else o->off += d != 0, o->far += far;
  }
}
static int after_by_va(const void *a, const void *b) {
  const u64 x = ((const struct after *)a)->va, y = ((const struct after *)b)->va;
  return x < y ? -1 : x > y;
}
/** Every page that's mapped: those the file has something of afterwards are to be that, and the others as they were. */
static struct off compare(const struct recording *r, const struct native_buffer *b) {
  struct off o = {0};
  u64 n = 0;
  for (u64 i = 0; i < r->afters; i++) n += r->after[i].size / PAGE;
  struct after *page = memory(n, sizeof *page);
  n = 0;
  for (u64 i = 0; i < r->afters; i++)
    for (u64 k = 0; k < r->after[i].size; k += PAGE) page[n++] = (struct after){r->after[i].va + k, PAGE, r->after[i].is + k};
  qsort(page, n, sizeof *page, after_by_va);
  o.all = n * PAGE;
  // (Reading video memory is slow for the CPU: once, and all of a page.)
  u8 is[PAGE];
  for (u64 i = 0; i < r->pieces; i++)
    for (u64 k = 0; k < r->piece[i].size; k += PAGE) {
      const u64 va = r->piece[i].va + k;
      const struct after *a = n == 0 ? NULL : bsearch(&(struct after){.va = va}, page, n, sizeof *page, after_by_va);
      memcpy(is, at(r, b, va), PAGE);
      differ(&o, is, a != NULL ? a->is : r->piece[i].was != NULL ? r->piece[i].was + k : NULL, a == NULL);
    }
  free(page);
  return o;
}
static void write_out(const struct recording *r, const struct native_buffer *b, const char *folder, const char *name) {
  char path[4096];
  snprintf(path, sizeof path, "%s/%s", folder, name);
  FILE *f = fopen(path, "wb");
  if (f == NULL) fail(path, strerror(errno));
  for (u64 i = 0; i < r->pieces; i++)
    for (u64 k = 0; k < r->piece[i].size && (r->piece[i].flags & 1); k += PAGE) fwrite(at(r, b, r->piece[i].va + k), 1, PAGE, f);
  if (fclose(f) != 0) fail(path, strerror(errno));
}
/** How many words a command has. */
static u32 words_of(u32 w) {
  if (w >> 29 == 0) return (w >> 23 & 63) < 0x10 ? 1 : (w & 255) + 2;
  const u32 op = w >> 16;
  return op == 0x680b || op == 0x6904 ? 1 : (w & (op == 0x7917 ? 0x1ff : 0xff)) + 2;
}
/** The commands ahead of the batch, up to the jump into it, with a look back after each. How many there are; `code` has WALK's memory. */
static u32 walk(const struct recording *r, const struct native_buffer *b, u32 *code) {
  u32 n = 0, steps = 0;
  for (u64 va = r->batch;;) {
    u32 w[300];
    for (u32 i = 0; i < 300; i++) {
      const u8 *from = at(r, b, va + 4 * i);
      if (from == NULL) w[i] = 0;
      else memcpy(&w[i], from, 4);
    }
    const u32 many = words_of(w[0]);
    if (many > 300 || (n + many + 6) * 4 > 8 * NATIVE_PAGES) return 0;
    memcpy(&code[n], w, many * 4);
    n += many;
    if (w[0] >> 23 == 0x31) return steps;
    if (w[0] >> 23 == 0x0a) return 0;
    va += 4 * many;
    if (w[0] == 0) continue;
    // PIPE_CONTROL: the command streamer waits, and a number is written.
    const u32 step[6] = {0x7a000004, 1 << 20 | 1 << 14, (u32)STEPS, (u32)(STEPS >> 32), ++steps, 0};
    memcpy(&code[n], step, sizeof step);
    n += 6;
  }
}
/** What was the last it came past, and what's next. */
static void tell_walk(const struct recording *r, const struct native_buffer *b, u32 came, u32 steps) {
  u64 va = r->batch;
  for (u32 step = 0;;) {
    u32 w[4] = {0};
    for (u32 i = 0; i < 4; i++)
      if (at(r, b, va + 4 * i) != NULL) memcpy(&w[i], at(r, b, va + 4 * i), 4);
    if (w[0] >> 23 == 0x31) break;
    if (w[0] != 0 && ++step == came + 1) {
      printf("native: it came past %u of %u commands, and not past %08x %08x %08x %08x at %llx\n", came, steps, w[0], w[1], w[2], w[3],
             (unsigned long long)va);
      return;
    }
    va += 4 * words_of(w[0]);
  }
  printf("native: it came past all %u commands ahead of the batch\n", steps);
}
static int by_time(const void *a, const void *b) {
  const u64 x = *(const u64 *)a, y = *(const u64 *)b;
  return x < y ? -1 : x > y;
}
static bool replay(const char *path, u32 times, const char *folder) {
  const char *name = strrchr(path, '/') != NULL ? strrchr(path, '/') + 1 : path;
  struct recording r;
  load(&r, path);
  struct native_buffer b;
  struct native_space s;
  struct native_queue q;
  if (!native_buffer_new(&card, &b, r.parts * NATIVE_PAGES, cards) || !native_space_new(&card, &s, FENCE, !strict) ||
      !native_queue_new(&s, &q, r.compute ? NATIVE_COMPUTE : NATIVE_RENDER)) fail(name, card.why);
  struct native_piece *map = memory(r.parts, sizeof *map);
  u32 n = 0;
  for (u64 i = 0; i < r.parts; i++) {
    if (n > 0 && map[n - 1].va + map[n - 1].bytes == r.part[i].va) map[n - 1].bytes += NATIVE_PAGES;
    else map[n++] = some(&b, r.part[i].at, r.part[i].va, NATIVE_PAGES);
  }
  put(&r, &b, true);
  bool good = native_map(&s, map, n);
  struct native_buffer ours = {0};
  u64 batch = r.batch;
  u32 steps = 0;
  if (walks) {
    if (!native_buffer_new(&card, &ours, 9 * NATIVE_PAGES, false)) fail(name, card.why);
    const struct native_piece there[2] = {some(&ours, 0, WALK, 8 * NATIVE_PAGES), some(&ours, 8 * NATIVE_PAGES, STEPS, NATIVE_PAGES)};
    if (!native_map(&s, there, 2)) fail(name, card.why);
    steps = walk(&r, &b, (u32 *)(void *)ours.cpu);
    if (steps == 0) printf("native: %s has no commands ahead of its batch\n", name);
    else batch = WALK;
  }
  u64 *took = memory(times, sizeof *took);
  for (u32 i = 0; good && i < times; i++) {
    if (i > 0) put(&r, &b, false);
    good = native_run(&q, batch, MOST, &took[i]) == NATIVE_DONE;
  }
  if (!good) printf("native: %s: NO: %s\n", name, card.why);
  else {
    const struct off o = compare(&r, &b);
    const u64 first = took[0];
    qsort(took, times, sizeof *took, by_time);
    // (As tests/render_replay.c has it: where edges and rounding meet one byte in a thousand may be another.)
    good = o.far * 1000 <= o.all && o.elsewhere == 0;
    printf("native: %s: %s %llu bytes, %llu off by one, %llu by more, %llu written elsewhere; %.3f ms first, %.3f the least, %.3f as a rule\n", name,
           good ? "yes:" : "NO:", (unsigned long long)o.all, (unsigned long long)(o.off - o.far), (unsigned long long)o.far,
           (unsigned long long)o.elsewhere, (double)first / 1e6, (double)took[0] / 1e6, (double)took[times / 2] / 1e6);
    if (folder != NULL) write_out(&r, &b, folder, name);
  }
  if (steps != 0) tell_walk(&r, &b, *(volatile u32 *)(void *)(ours.cpu + 8 * NATIVE_PAGES), steps);
  fflush(stdout);
  free(took);
  free(map);
  native_queue_free(&q);
  native_space_free(&s);
  native_buffer_free(&card, &b);
  if (walks) native_buffer_free(&card, &ours);
  unload(&r);
  return good;
}

// --------------------------------------------------------- what goes wrong

static bool all_well = true;
static void step(bool ok, const char *what) {
  printf("native: %s %s%s%s\n", ok ? "yes:" : "NO:", what, ok ? "" : ": ", ok ? "" : card.why);
  fflush(stdout);
  all_well &= ok;
}
enum { CODE = 0x100000, DATA = 0x200000, THERE = 0x7f0000 };
static u32 *code;
/** A batch that stores a word. */
static u64 stores(u32 place, u64 va, u32 v) {
  u32 *b = code + place * 16;
  b[0] = 0x10000002, b[1] = (u32)va, b[2] = (u32)(va >> 32), b[3] = v, b[4] = 0x05000000;
  return CODE + place * 64;
}
static void trials(void) {
  struct native_buffer batches, one, two;
  struct native_space s;
  static _Alignas(65536) u32 mine[4 * NATIVE_PAGES / 4];
  step(native_buffer_new(&card, &batches, NATIVE_PAGES, false) && native_buffer_new(&card, &one, 4 * NATIVE_PAGES, cards) &&
           native_buffer_new(&card, &two, 4 * NATIVE_PAGES, cards) && native_space_new(&card, &s, FENCE, false),
       "memory and an address space");
  if (!all_well) return;
  code = (u32 *)(void *)batches.cpu;
  volatile u32 *const a = (volatile u32 *)(void *)one.cpu, *const b = (volatile u32 *)(void *)two.cpu;
  struct native_buffer none;
  step(!native_buffer_new(&card, &none, 4096, cards), "half a page isn't memory");
  const struct native_piece first = some(&one, 0, DATA, 4 * NATIVE_PAGES), second = some(&two, 0, DATA, 4 * NATIVE_PAGES),
                            nothing = {.what = NATIVE_NOTHING, .va = DATA, .bytes = 4 * NATIVE_PAGES}, reads = some(&batches, 0, CODE, NATIVE_PAGES);
  step(native_map(&s, (struct native_piece[]){reads, first}, 2), "two mappings at once");
  const struct native_piece past = some(&one, 4 * NATIVE_PAGES, DATA, NATIVE_PAGES);
  step(!native_map(&s, &past, 1), "nothing's mapped that's past a buffer's end");
  static const char *const names[] = {"render", "compute", "copy"};
  for (enum native_engine e = 0; e <= NATIVE_COPY; e++) {
    const char *who = names[e];
    char name[100];
    struct native_queue q;
#define STEP(ok, ...) (snprintf(name, sizeof name, __VA_ARGS__), step(ok, name))
    STEP(native_queue_new(&s, &q, e) && native_map(&s, &first, 1), "%s: a queue, and it's mapped again, over itself", who);
    a[0] = b[0] = 0;
    STEP(native_run(&q, stores(0, DATA, 0x1111), MOST, NULL) == NATIVE_DONE && a[0] == 0x1111, "%s stores a word", who);
    // What's mapped otherwise is so for the very next batch, and the one before had the old one.
    STEP(native_map(&s, &second, 1) && native_run(&q, stores(1, DATA, 0x2222), MOST, NULL) == NATIVE_DONE && a[0] == 0x1111 && b[0] == 0x2222,
         "%s stores another where the same address leads to by now", who);
    // This process's own memory, of which one page is elsewhere.
    const struct native_piece own = {NATIVE_OURS, NATIVE_SNOOPED, false, 0, (u64)(uintptr_t)mine, DATA, 4 * NATIVE_PAGES};
    const struct native_piece page = {NATIVE_OURS, NATIVE_SNOOPED, false, 0, (u64)(uintptr_t)mine + 3 * PAGE, DATA + PAGE, PAGE};
    STEP(native_map(&s, &own, 1) && native_map(&s, &page, 1) && native_run(&q, stores(0, DATA + 8, 0x77), MOST, NULL) == NATIVE_DONE &&
             native_run(&q, stores(1, DATA + PAGE + 8, 0x78), MOST, NULL) == NATIVE_DONE && ((volatile u32 *)mine)[2] == 0x77 &&
             ((volatile u32 *)mine)[3 * PAGE / 4 + 2] == 0x78 && ((volatile u32 *)mine)[PAGE / 4 + 2] == 0,
         "%s stores into this process's memory, and into a page of it that's mapped elsewhere", who);
    memset(mine, 0, sizeof mine);
    const struct native_piece null = {NATIVE_NULL, 0, false, 0, 0, DATA, 4 * NATIVE_PAGES};
    STEP(native_map(&s, &null, 1) && native_run(&q, stores(0, DATA, 0x79), MOST, NULL) == NATIVE_DONE && b[0] == 0x2222, "%s stores where it's lost", who);
    native_map(&s, &second, 1);
    // Another queue has nothing to do with one that hangs.
    struct native_queue other;
    code[32] = 0x18800101, code[33] = CODE + 128, code[34] = 0;
    STEP(native_queue_new(&s, &other, e == NATIVE_COPY ? NATIVE_RENDER : NATIVE_COPY) && native_give(&q, CODE + 128) && native_look(&q) == NATIVE_BUSY &&
             native_run(&other, stores(1, DATA, 0x3333), MOST, NULL) == NATIVE_DONE && b[0] == 0x3333 && native_look(&q) == NATIVE_BUSY,
         "%s: a batch that never ends, and another engine goes on", who);
    native_queue_free(&other);
    native_queue_free(&q);
    STEP(native_queue_new(&s, &q, e) && native_run(&q, stores(0, DATA, 0x4444), MOST, NULL) == NATIVE_DONE && b[0] == 0x4444,
         "%s: it's stopped, and the next one runs", who);
    STEP(native_map(&s, &nothing, 1) && native_run(&q, stores(1, DATA, 0x5555), MOST, NULL) == NATIVE_HUNG && b[0] == 0x4444,
         "%s: one that writes where nothing is any more is given up", who);
    native_queue_free(&q);
    STEP(native_queue_new(&s, &q, e) && native_map(&s, &second, 1) && native_run(&q, stores(0, DATA, 0x6666), MOST, NULL) == NATIVE_DONE && b[0] == 0x6666,
         "%s: and the next one runs", who);
    native_queue_free(&q);
  }
  // Many mappings, by which every second 64 KiB of a buffer are elsewhere.
  enum { MANY = 1500 };
  struct native_buffer large;
  struct native_queue q;
  static struct native_piece pieces[MANY];
  step(native_buffer_new(&card, &large, MANY * NATIVE_PAGES, cards) && native_queue_new(&s, &q, NATIVE_RENDER), "a larger buffer");
  for (u32 i = 0; i < MANY; i++) pieces[i] = some(&large, (MANY - 1 - i) * NATIVE_PAGES, 0x100000000ull + 2 * i * NATIVE_PAGES, NATIVE_PAGES);
  bool right = native_map(&s, pieces, MANY);
  for (u32 i = 0; right && i < MANY; i += 149)
    right = native_run(&q, stores(3, pieces[i].va + 64, i + 1), MOST, NULL) == NATIVE_DONE &&
            *(volatile u32 *)(void *)(large.cpu + pieces[i].from + 64) == i + 1;
  step(right, "1500 mappings, and each leads where it should");
  native_queue_free(&q);
  native_space_free(&s);
  step(native_space_new(&card, &s, FENCE, true) && native_map(&s, &reads, 1) && native_queue_new(&s, &q, NATIVE_RENDER) &&
           native_run(&q, stores(0, THERE, 1), MOST, NULL) == NATIVE_DONE, "with scratch pages a write to nowhere hurts nobody");
  native_queue_free(&q);
  native_space_free(&s);
  native_buffer_free(&card, &large);
  native_buffer_free(&card, &one);
  native_buffer_free(&card, &two);
  native_buffer_free(&card, &batches);
}

int main(int argc, char **argv) {
  const char *path = "/dev/dri/renderD128", *folder = NULL;
  long times = 1;
  bool mine = false, tries = false;
  static const struct option options[] = {{"my-card", no_argument, NULL, 'm'}, {NULL, 0, NULL, 0}};
  for (int o; (o = getopt_long(argc, argv, "d:vswn:o:t", options, NULL)) != -1;) switch (o) {
    case 'd': path = optarg; break;
    case 'v': cards = true; break;
    case 's': strict = true; break;
    case 'w': walks = true; break;
    case 'n': times = atol(optarg); break;
    case 'o': folder = optarg; break;
    case 't': tries = true; break;
    case 'm': mine = true; break;
    default: return 2;
    }
  if (times < 1 || times > 100000 || (optind == argc) != tries) return fprintf(stderr, "native_replay [-d PATH] [-v] [-s] [-w] [-n TIMES] [-o FOLDER] FILE..., or -t\n"), 2;
  if (!mine && access("/modules/order", F_OK) != 0)
    return fprintf(stderr, "this isn't the VM of tests/linux.sh: with --my-card it's run on the computer's own card, which may hang\n"), 2;
  if (mine && tries) return fprintf(stderr, "batches that hang are for the VM alone\n"), 2;
  if (!native_open(&card, path)) fail("the card", card.why);
  printf("native: device %04x, revision %u, version %u.%02u, %llu MiB of video memory; the batches' is %s\n", card.device, card.revision, card.major,
         card.minor, (unsigned long long)card.vram >> 20, cards ? "of it" : "the machine's");
  if (tries) trials();
  for (int i = optind; i < argc; i++) all_well &= replay(argv[i], (u32)times, folder);
  native_close(&card);
  printf("native: %s\n", all_well ? "all is well" : "something is wrong");
  return !all_well;
}
