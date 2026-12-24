// --record: batches of the render and compute engines, written down with the
// memory they look at, a file each, as tests/render_replay.c has them drawn
// again: whoever has a picture that's wrong or slow can send one.
//
// Memory is copied a page at a time, when the engine or a shader first comes
// to it, before anything is written there. What a context was told by batches
// before is made commands again (render_state_commands(), engine_reg_commands()),
// which go ahead of the batch in a place of their own. What it wrote is in the
// file as it is when the batch ends.
//
// It isn't exact where others change memory while the batch runs, or where a
// page is in an address space twice.
#include "engines.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct page {
  /** Its address + 1; 0: this place is free. */
  u64 va;
  const u8 *now;
  /** As it was. */
  u8 *was;
  bool may_write, written;
};
struct recording {
  bool on;
  /** What it does now isn't recorded: there was no folder when it began. */
  bool passes;
  u64 root, batch, draws;
  struct page *pages;
  u32 n, room;
  u32 before[4096];
  u32 before_n;
};
struct recorder {
  /** By engine. */
  struct recording all[ENGINES];
  /** Shaders' threads come at once. */
  pthread_mutex_t lock;
  u32 files;
  u64 written;
};
/** Where the commands ahead of a batch are tried to be put first, and how much is written at the most. */
#define AHEAD 0x5b5800000000ull
#define MOST (32 * GIB)

void record_new(struct card *c) {
  if (c->o.record == NULL) return;
  c->recorder = calloc(1, sizeof *c->recorder);
  if (c->recorder == NULL) bug("no memory");
  pthread_mutex_init(&c->recorder->lock, NULL);
}

// ------------------------------------------------------------------ memory

static struct page *find(struct recording *r, u64 va) {
  u64 i = va / PAGE * 0x9e3779b97f4a7c15ull >> 20;
  for (;; i++) {
    struct page *p = &r->pages[i % r->room];
    if (p->va == 0 || p->va == va + 1) return p;
  }
}
static void grow(struct recording *r) {
  struct page *const old = r->pages;
  const u32 n = r->room;
  r->room = n == 0 ? 1024 : n * 2;
  r->pages = calloc(r->room, sizeof *r->pages);
  if (r->pages == NULL) bug("no memory to record in");
  for (u32 i = 0; i < n; i++)
    if (old[i].va != 0) *find(r, old[i].va - 1) = old[i];
  free(old);
}
void record_page(struct card *c, const struct space *s, u64 va, const u8 *at, bool may_write, bool write) {
  struct recorder *const all = c->recorder;
  at -= va % PAGE;
  va &= ~(u64)(PAGE - 1);
  pthread_mutex_lock(&all->lock);
  for (int e = 0; e < ENGINES; e++) {
    struct recording *r = &all->all[e];
    if (!r->on || r->root != s->root) continue;
    if (r->n * 2 >= r->room) grow(r);
    struct page *p = find(r, va);
    if (p->va == 0) {
      *p = (struct page){.va = va + 1, .now = at, .was = malloc(PAGE), .may_write = may_write};
      if (p->was == NULL) bug("no memory to record in");
      memcpy(p->was, at, PAGE);
      r->n++;
    }
    p->written |= write;
  }
  pthread_mutex_unlock(&all->lock);
}

// ----------------------------------------------------------------- batches

static void forget(struct card *c, struct recording *r) {
  for (u32 i = 0; i < r->room; i++) free(r->pages[i].was);
  free(r->pages);
  r->pages = NULL;
  r->n = r->room = 0;
  r->on = false;
  c->recording = false;
  for (int e = 0; e < ENGINES; e++) c->recording |= c->recorder->all[e].on;
}
static void begin(struct card *c, struct engine_state *e, struct recording *r) {
  r->on = true;
  r->root = e->space.root;
  r->batch = e->batch[0].at;
  r->draws = render_draws(c, e->id);
  r->before_n = render_state_commands(c, e->id, r->before, COUNT(r->before));
  r->before_n += engine_reg_commands(c, e, r->before + r->before_n, COUNT(r->before) - r->before_n);
  grow(r);
  c->recording = true;
  engine_forget_views(e);
}

static int by_address(const void *a, const void *b) {
  const u64 x = ((const struct page *)a)->va, y = ((const struct page *)b)->va;
  return x < y ? -1 : x > y;
}
static bool zeros(const u8 *p) { return p[0] == 0 && memcmp(p, p + 1, PAGE - 1) == 0; }
static void word(FILE *f, u64 w) { fwrite(&w, 8, 1, f); }
/** The file: its form is in tests/render_replay.c. */
static bool write_file(FILE *f, struct engine_state *e, struct recording *r, bool ended) {
  // The commands ahead of the batch, and a jump to it.
  u64 ahead = AHEAD;
  const u32 pages = (r->before_n * 4 + 12 + PAGE - 1) / PAGE;
  for (u32 i = 0; i < pages; i++)
    if (find(r, ahead + i * PAGE)->va != 0) ahead += 64 * MIB, i = ONES;
  for (u32 i = 0; i < pages; i++) {
    if (r->n * 2 >= r->room) grow(r);
    *find(r, ahead + i * PAGE) = (struct page){.va = ahead + i * PAGE + 1, .was = calloc(1, PAGE)};
    r->n++;
  }
  const u32 jump[3] = {0x18800101, (u32)r->batch, (u32)(r->batch >> 32)};
  for (u32 i = 0; i < r->before_n + 3; i++)
    memcpy(find(r, ahead + i * 4 / PAGE * PAGE)->was + i * 4 % PAGE, i < r->before_n ? &r->before[i] : &jump[i - r->before_n], 4);

  struct page *all = malloc(r->n * sizeof *all);
  struct piece {
    u64 va, size, flags;
  } *piece = calloc(r->n, sizeof *piece);
  if (all == NULL || piece == NULL) bug("no memory to record in");
  u32 n = 0, m = 0;
  for (u32 i = 0; i < r->room; i++)
    if (r->pages[i].va != 0) all[n++] = r->pages[i];
  qsort(all, n, sizeof *all, by_address);
  for (u32 i = 0; i < n; i++) {
    const u64 va = all[i].va - 1, flags = (all[i].may_write ? 1 : 0) | (zeros(all[i].was) ? 2 : 0);
    if (m > 0 && piece[m - 1].va + piece[m - 1].size == va && piece[m - 1].flags == flags) piece[m - 1].size += PAGE;
    else piece[m++] = (struct piece){va, PAGE, flags};
  }
  fwrite(is_compute(e) ? "B580comp" : "B580draw", 1, 8, f);
  word(f, ahead);
  word(f, m);
  fwrite(piece, sizeof *piece, m, f);
  for (u32 i = 0; i < n; i++)
    if (!zeros(all[i].was)) fwrite(all[i].was, 1, PAGE, f);

  // And what's there now, where that's something else.
  if (ended) {
    u64 changed = 0;
    for (u32 i = 0; i < n; i++) {
      all[i].written = all[i].written && memcmp(all[i].was, all[i].now, PAGE) != 0;
      changed += all[i].written;
    }
    word(f, changed);
    for (u32 i = 0; i < n; i++)
      if (all[i].written) word(f, all[i].va - 1), word(f, PAGE);
    for (u32 i = 0; i < n; i++)
      if (all[i].written) fwrite(all[i].now, 1, PAGE, f);
  }
  free(all);
  free(piece);
  return ferror(f) == 0;
}
static void end(struct card *c, struct engine_state *e, struct recording *r) {
  struct recorder *const all = c->recorder;
  const u64 draws = render_draws(c, e->id) - r->draws;
  if (draws == 0) return;
  char name[4096];
  int fd = -1;
  // (Names that are there already are another run's.)
  while (fd < 0 && all->files < 1000000) {
    snprintf(name, sizeof name, "%s/%05u-%s.b580", c->o.record, all->files++, e->info->name);
    fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0 && errno != EEXIST) break;
  }
  FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
  bool good = f != NULL && write_file(f, e, r, !e->stuck);
  const long size = f != NULL ? ftell(f) : 0;
  if (f != NULL) good &= fclose(f) == 0;
  if (!good) fprintf(stderr, "%s can't be written: %s\n", name, strerror(errno));
  else
    fprintf(stderr, "%s: %llu draws or dispatches, %ld KiB%s\n", name, (unsigned long long)draws, size / 1024,
            e->stuck ? ", and it doesn't come to its end" : "");
  all->written += (u64)size;
  if (all->written > MOST) {
    fprintf(stderr, "nothing more is recorded: that's %llu GiB\n", MOST / GIB);
    c->o.record = NULL;
  }
}
void record_look(struct card *c, struct engine_state *e) {
  struct recording *r = &c->recorder->all[e->id];
  if (r->on) {
    if (e->depth > 0 && !e->stuck) return;
    end(c, e, r);
    forget(c, r);
  }
  if (e->depth == 0) r->passes = false;
  if (r->passes || e->depth != 1 || e->stuck || e->restoring || e->midway || e->batch[0].ggtt || !e->has_space) return;
  if (!is_render(e) && !is_compute(e)) return;
  r->passes = true;
  if (c->o.record != NULL && access(c->o.record, W_OK | X_OK) == 0) begin(c, e, r);
}
void record_unmapped(struct card *c) {
  for (int e = 0; e < ENGINES && c->recording; e++) {
    struct recording *r = &c->recorder->all[e];
    if (!r->on) continue;
    fprintf(stderr, "memory of the machine's went while a batch was being recorded, which isn't written\n");
    forget(c, r);
  }
}
void record_leave(struct card *c, struct engine_state *e) {
  struct recording *r = &c->recorder->all[e->id];
  r->passes = false;
  if (!r->on) return;
  if (render_draws(c, e->id) != r->draws)
    fprintf(stderr, "%s: a batch that was being recorded was taken off the engine, and isn't written\n", e->info->name);
  forget(c, r);
}
