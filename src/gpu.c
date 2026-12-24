// The host's GPU for the card's shaders (--gpu): which programs it has. They're
// translated and compiled on a thread of their own, as that takes the driver
// tens of milliseconds, and sometimes seconds; until a program is there the CPU
// does its threads. What can't be translated is the CPU's for good. That thread
// opens the GPU, too, when the card starts: nobody ever waits for it (but
// tests).
#define _GNU_SOURCE
#include "gpu_run.h"
#include "gpu_cache.h"
#include "gpu_text.h"
#include "guc.h"
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
  BUCKETS = 256,
  /** As many programs as there are at most: then no new ones are made. */
  PROGRAMS_MOST = 4096,
  /** Programs of the same code, for other surfaces each. */
  KINDS_MOST = 12,
  BUDGET_FIRST = 256,
};
bool (*gpu_translate)(const struct gpu_ask *a, struct gpu_made *m) = gpu_code;

struct gpu_programs {
  /** Whether the GPU is there. Written by the thread, which nobody else does anything with before that. */
  _Atomic enum { OPENING, OPEN, REFUSED } opened;
  char why[200];
  struct gpu_texts *texts;
  struct gpu_program *buckets[BUCKETS];
  u32 many;
  /** Those that are to be made, in order. */
  pthread_mutex_t lock;
  pthread_cond_t changed;
  pthread_t maker;
  bool made, ends;
  struct gpu_program *line[64];
  u32 first, waiting;
};

// --------------------------------------------------------------- programs

/** Words of SPIR-V in a module at most. (Mesa takes 1 s for each 8 to 9 thousand on an Arc.) */
enum { WORDS_MOST = 400000 };
/** What this program is, as a hash: another translator may make something else of the same code. false: that's not to be had. */
static bool itself(u8 hash[32]) {
  static u8 is[32];
  static enum { NEW, KNOWN, UNKNOWN_ } state;
  if (state == NEW) {
    state = UNKNOWN_;
    const int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    struct stat s;
    if (fd >= 0 && fstat(fd, &s) == 0 && s.st_size > 0) {
      void *const all = mmap(NULL, (size_t)s.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (all != MAP_FAILED) {
        sha256(all, (u64)s.st_size, is);
        munmap(all, (size_t)s.st_size);
        state = KNOWN;
      }
    }
    if (fd >= 0) close(fd);
  }
  memcpy(hash, is, sizeof is);
  return state == KNOWN;
}
/** What a translation is called on disk (gpu_cache.h): by all that it comes from. */
static bool name_of(const struct gpu_ask *a, u8 name[32]) {
  struct {
    u8 self[32], code[32], textures[32];
    u32 bytes, grfs, lanes, cr0, group, slm, barriers, from, textures_n;
    struct gpu_given given[GPU_GIVEN];
    struct gpu_can can;
  } all;
  memset(&all, 0, sizeof all);
  if (!itself(all.self)) return false;
  sha256(a->code, a->bytes, all.code);
  // (What's bound is a part of the program; there's nothing between its words.)
  _Static_assert(sizeof(struct gpu_texture) == 26 * 4, "a texture has something that isn't a word");
  if (a->textures_n != 0) sha256(a->textures, a->textures_n * sizeof *a->textures, all.textures);
  all.textures_n = a->textures_n;
  all.bytes = a->bytes, all.grfs = a->grfs, all.lanes = a->lanes, all.cr0 = a->cr0, all.group = a->group, all.slm = a->slm, all.barriers = a->barriers, all.from = a->from;
  memcpy(all.given, a->given, sizeof all.given);
  memcpy(&all.can, a->can, sizeof all.can);
  sha256(&all, sizeof all, name);
  return true;
}
/** As it was translated an earlier time. What a file says is to make sense at the least, whoever wrote it. */
static bool found(const struct gpu_ask *a, const u8 name[32], struct gpu_made *m, bool *good) {
  u64 n = 0;
  u8 *const all = gpu_cache_get(name, &n);
  bool fine = all != NULL && n >= sizeof *m;
  if (fine) {
    memcpy(m, all, sizeof *m);
    m->words = NULL;
    m->why[sizeof m->why - 1] = 0;
    *good = m->count != 0;
    fine = n == sizeof *m + m->count * 4ull;
    if (fine && *good) {
      const struct gpu_can *const can = a->can;
      fine = m->of_thread != 0 && m->invocations != 0 && m->invocations <= can->invocations && m->invocations % m->of_thread == 0 && m->count > 5 && m->count <= WORDS_MOST &&
             (m->subgroup == 0 || (m->subgroup >= can->subgroup_least && m->subgroup <= can->subgroup_most && (m->subgroup & (m->subgroup - 1)) == 0)) &&
             (m->words = malloc(m->count * 4ull)) != NULL;
      if (fine) memcpy(m->words, all + sizeof *m, m->count * 4ull);
      fine = fine && m->words[0] == 0x07230203;
    }
  }
  free(all);
  if (fine) return true;
  free(m->words);
  *m = (struct gpu_made){0};
  return false;
}
static void keep(const u8 name[32], const struct gpu_made *m, bool good) {
  const u64 n = sizeof *m + (good ? m->count * 4ull : 0);
  u8 *const all = malloc(n);
  if (all == NULL) return;
  struct gpu_made head;
  memcpy(&head, m, sizeof head);
  head.words = NULL;
  if (!good) head.count = 0;
  memcpy(all, &head, sizeof head);
  if (good) memcpy(all + sizeof head, m->words, m->count * 4ull);
  gpu_cache_put(name, all, n);
  free(all);
}
/** The translator, or what it said of the same program an earlier time. */
static bool translate(const struct gpu_ask *a, struct gpu_made *m) {
  u8 name[32];
  bool good = false;
  // (Tests have others in its place.)
  const bool kept = gpu_translate == gpu_code && name_of(a, name);
  if (kept && found(a, name, m, &good)) return good;
  good = gpu_translate(a, m);
  if (good && m->count > WORDS_MOST) {
    snprintf(m->why, sizeof m->why, "it's %u words of SPIR-V, which would take a compiler minutes", m->count);
    good = false;
  }
  if (kept) keep(name, m, good);
  return good;
}
/** One module of a program: from its start, or from behind a message to the sampler. */
static struct gpu_pipeline *module_of(struct gpu *g, struct gpu_program *p, u32 from, struct gpu_made *m) {
  struct gpu_ask a = p->ask;
  a.from = from;
  *m = (struct gpu_made){0};
  struct gpu_pipeline *made = NULL;
  const u64 began = pool_clock();
  if (translate(&a, m)) {
    const u64 compiles = pool_clock();
    if ((made = gpu_pipeline_new(g->d, m->words, m->count, m->subgroup, NULL, 0)) == NULL)
      snprintf(m->why, sizeof m->why, "the host's driver doesn't take what was made of it");
    if (getenv("GPU_SAYS") != NULL)
      fprintf(stderr, "  %u bytes from %x on: %u words of SPIR-V in %.0f ms, compiled in %.0f\n", a.bytes, from, m->count, (double)(compiles - began) / 1e6, (double)(pool_clock() - compiles) / 1e6);
  }
  free(m->words);
  m->words = NULL;
  char name[64];
  snprintf(name, sizeof name, "%u bytes from %x: %u words", p->ask.bytes, from, m->count);
  gpu_name(g->d, made, name);
  return made;
}
/** Where it's likely that threads come back, and what's wanted of them there. */
static void find_finals(struct gpu_program *p) {
  for (int n = 0; n < 2; n++) {
    struct gpu_final *const f = &p->finals[n];
    f->ip = ONES;
    const struct gpu_target *const t = &p->targets[n];
    u64 regs[4];
    memcpy(regs, t->reads, sizeof regs);
    if (t->ip == ONES || (!t->ends && !gpu_code_wants(&p->ask, t->ip, regs))) continue;
    u32 many = 0, place = 0;
    bool there = true;
    for (u32 r = 0; r < GRFS; r++) {
      const bool kept = p->made.kept[r / 64] >> r % 64 & 1;
      if (regs[r / 64] >> r % 64 & 1) {
        there &= kept && many < COUNT(f->places) && place < 256;
        if (there) f->grfs[many] = (u8)r, f->places[many++] = (u8)place;
      }
      place += kept;
    }
    if (getenv("GPU_SAYS") != NULL) fprintf(stderr, "  at its message to render targets at byte %x %u registers are wanted%s\n", t->ip, many, there ? "" : ", or more: too many");
    if (!there) continue;
    f->ip = t->ip;
    f->many = many;
    if (many > p->packed) p->packed = many;
  }
}
static void make(struct gpu *g, struct gpu_program *p) {
  const bool says = getenv("GPU_SAYS") != NULL;
  p->pipeline = module_of(g, p, 0, &p->made);
  p->kept = 0;
  for (int i = 0; i < 4; i++) p->kept += (u32)__builtin_popcountll(p->made.kept[i]);
  if (p->pipeline != NULL) find_finals(p);
  // What it asks the sampler is done for all threads at once, by a pipeline that isn't the program's; and then they go on.
  if (p->pipeline != NULL && p->messages_n != 0) p->links = calloc(p->messages_n, sizeof *p->links);
  for (u32 i = 0; p->links != NULL && i < p->messages_n; i++) {
    struct gpu_link *const l = &p->links[p->links_n];
    // (Those it does itself never stop.)
    bool within = false;
    for (u32 n = 0; n < p->ask.textures_n && p->made.samples; n++) within |= p->ask.textures[n].ip == p->messages[i].ip;
    if (within) continue;
    l->sampler = gpu_sampling_of(g->samplers, &p->messages[i], p->made.kept, &l->sampling);
    if (says) fprintf(stderr, "  its message to the sampler at byte %x (%08x): %s\n", p->messages[i].ip, p->messages[i].descriptor, l->sampler != NULL ? "made" : "the CPU's");
    if (l->sampler == NULL) continue;
    l->slot = p->messages[i].bindless || (p->messages[i].descriptor & 255) >= 240 ? 240 : p->messages[i].descriptor & 255;
    p->links_n++;
    struct gpu_made m = {0};
    l->goes_on = module_of(g, p, p->messages[i].next, &m);
    if (l->goes_on != NULL && memcmp(m.kept, p->made.kept, sizeof m.kept) != 0) bug("a program's modules don't leave the same registers");
    if (says && l->goes_on == NULL) fprintf(stderr, "  behind it: %s\n", m.why);
  }
  if (says)
    fprintf(stderr, "a program of %u bytes for the GPU, with %u of %u messages to the sampler: %s\n", p->ask.bytes, p->made.samples ? p->ask.textures_n : 0, p->messages_n,
            p->pipeline != NULL ? "made" : p->made.why);
  atomic_store(&p->state, p->pipeline != NULL ? GPU_READY : GPU_NEVER);
}
/** The device, and what all programs have in common. */
static bool opens(struct gpu *g) {
  struct gpu_programs *const a = g->programs;
  if ((g->d = gpu_device_open(g->c->o.gpu_name, a->why, sizeof a->why)) == NULL) return false;
  g->table = gpu_table_new(g->c, g->d);
  g->surfaces = gpu_surfaces_new(g->c, g->d);
  g->samplers = gpu_samplers_new(g->d);
  g->pack = gpu_pack_new(g->d);
  a->texts = gpu_texts_new();
  if (g->table != NULL && g->surfaces != NULL && g->samplers != NULL && g->pack != NULL && a->texts != NULL) return true;
  snprintf(a->why, sizeof a->why, "%s has no memory for it, or doesn't take a shader", gpu_device_name(g->d));
  return false;
}
static void *maker(void *arg) {
  struct gpu *const g = arg;
  struct gpu_programs *const a = g->programs;
  const bool there = opens(g);
  if (there) fprintf(stderr, "b580: shaders run on the %s, too\n", gpu_device_name(g->d));
  else fprintf(stderr, "b580: --gpu: %s: shaders run on the CPU\n", a->why);
  // (It may take as long as it likes: the guest, and those who draw, come first. No less than this, though, as the driver may have locks
  // that they wait for.)
  setpriority(PRIO_PROCESS, (id_t)gettid(), 19);
  pthread_mutex_lock(&a->lock);
  atomic_store(&a->opened, there ? OPEN : REFUSED);
  pthread_cond_broadcast(&a->changed);
  for (;;) {
    while (a->waiting == 0 && !a->ends) pthread_cond_wait(&a->changed, &a->lock);
    if (a->ends) break;
    struct gpu_program *const p = a->line[a->first];
    pthread_mutex_unlock(&a->lock);
    make(g, p);
    pthread_mutex_lock(&a->lock);
    a->first = (a->first + 1) % COUNT(a->line);
    a->waiting--;
    pthread_cond_broadcast(&a->changed);
  }
  pthread_mutex_unlock(&a->lock);
  return NULL;
}
static bool same_ask(const struct gpu_ask *a, const struct gpu_ask *b) {
  return a->bytes == b->bytes && a->grfs == b->grfs && a->lanes == b->lanes && a->cr0 == b->cr0 && a->group == b->group && a->slm == b->slm &&
         a->barriers == b->barriers && memcmp(a->given, b->given, sizeof a->given) == 0 && memcmp(a->code, b->code, a->bytes) == 0;
}
static bool same_textures(const struct gpu_ask *a, const struct gpu_ask *b) {
  return a->textures_n == b->textures_n && (a->textures_n == 0 || memcmp(a->textures, b->textures, a->textures_n * sizeof *a->textures) == 0);
}
/** What a program can be made for, of what's bound for its messages to the sampler: which of them it can do by itself then. */
static u32 textures_of(struct gpu *g, struct worker *w, const struct shader *s, const struct gpu_text *k, struct gpu_texture *t, u8 *which) {
  u32 n = 0, slots[GPU_BOUND], places = 0;
  if (k->messages_n == 0) return 0;
  struct gpu_push unused;
  gpu_surfaces_ready(g->surfaces, w, &unused);
  for (u32 i = 0; i < k->messages_n && n < GPU_TEXTURES; i++) {
    const struct gpu_message *const m = &k->messages[i];
    if (!gpu_texture_of(g->surfaces, w, gpu_device_can(g->d), s, m, &t[n])) continue;
    const u32 slot = m->descriptor & 255;
    u32 place = 0;
    while (place < places && slots[place] != slot) place++;
    if (place == GPU_BOUND) continue;
    if (place == places) slots[places++] = slot;
    t[n].place = place;
    which[n++] = (u8)i;
  }
  return n;
}
struct gpu_scratch {
  u64 at;
  u32 each, numbers;
};
/** Where a shader's scratch memory is, by the surface that r0.5 says, and which numbers lead to where nothing of the guest's is. */
static bool scratch_of(struct worker *w, const struct shader *s, struct gpu_scratch *to) {
  u32 state[16];
  u64 at;
  struct region_look l;
  const struct space *const space = &w->x->job.space;
  if (!space_read(w->x->c, space, s->surfaces + (s->r0_5 >> 10 << 6), state, sizeof state, NULL, &at) || state[0] >> 29 != TYPE_SCRATCH) return false;
  to->each = (state[3] & 0x3ffff) + 1;
  to->at = (state[8] | (u64)state[9] << 32) & 0xffffffffffffull;
  // (Two TiB on, or less if they're small: what's added to a number is still one.)
  const u64 far = 2048ull * GIB / to->each & ~1023ull, numbers = far < BIT(30) ? far : BIT(30);
  if (to->each < 64 || to->at + 4096ull * GIB >= BIT64(47)) return false;
  to->numbers = (u32)numbers;
  const u64 there = to->at + numbers * to->each;
  for (u64 n = 0; n <= GPU_SCRATCH_MOST; n += 2 * MIB) {
    space_look(w->x->c, space, there + n, &l);
    if (l.pages != NULL || l.large != 0) return false;
  }
  return true;
}
struct gpu_program *gpu_program_of(struct gpu *g, struct worker *w, const struct shader *s, struct gpu_ask *a) {
  struct gpu_programs *const all = g->programs;
  const struct gpu_text *const k = gpu_text_at(g->programs->texts, g->c, &w->x->job.space, s->instructions);
  struct gpu_scratch own = {0};
  if (k == NULL || (k->numbered && s->r0_5 != 0) || (k->scratch && s->r0_5 != 0 && !scratch_of(w, s, &own))) return NULL;
  a->code = k->bytes;
  a->bytes = k->n;
  a->can = gpu_device_can(g->d);
  u32 hash = 2166136261u ^ a->lanes ^ a->cr0 << 8 ^ a->group << 16 ^ a->slm;
  for (u32 i = 0; i + 4 <= k->n; i += 4) {
    u32 word;
    memcpy(&word, k->bytes + i, 4);
    hash = (hash ^ word) * 16777619u;
  }
  struct gpu_program **const bucket = &all->buckets[(hash ^ hash >> 16) % BUCKETS];
  struct gpu_texture textures[GPU_TEXTURES];
  u8 which[GPU_TEXTURES];
  a->textures = textures;
  a->textures_n = textures_of(g, w, s, k, textures, which);
  struct gpu_program *p = *bucket;
  u32 kinds = 0;
  for (; p != NULL; p = p->more) {
    if (!same_ask(&p->ask, a)) continue;
    if (same_textures(&p->ask, a)) break;
    kinds++;
  }
  if (p == NULL && kinds >= KINDS_MOST && a->textures_n != 0) {
    // (Something else is bound each time: then there's one for whatever that is.)
    a->textures_n = 0;
    for (p = *bucket; p != NULL && !(same_ask(&p->ask, a) && same_textures(&p->ask, a));) p = p->more;
  }
  if (p == NULL) {
    if (all->many == PROGRAMS_MOST) return NULL;
    pthread_mutex_lock(&all->lock);
    const bool room = all->waiting < COUNT(all->line);
    pthread_mutex_unlock(&all->lock);
    if (!room) return NULL;
    struct gpu_texture *mine = NULL;
    p = calloc(1, sizeof *p);
    if (p == NULL || (p->code = malloc(k->n + 16)) == NULL || (p->messages = calloc(k->messages_n + 1, sizeof *p->messages)) == NULL ||
        (mine = calloc(a->textures_n + 1, sizeof *mine)) == NULL || (p->asked = calloc(a->textures_n + 1, sizeof *p->asked)) == NULL) {
      free(mine);
      if (p != NULL) free(p->code), free(p->messages);
      free(p);
      return NULL;
    }
    memcpy(p->code, k->bytes, k->n + 16);
    memcpy(p->messages, k->messages, k->messages_n * sizeof *p->messages);
    memcpy(mine, textures, a->textures_n * sizeof *mine);
    for (u32 n = 0; n < a->textures_n; n++) p->asked[n] = &p->messages[which[n]];
    p->messages_n = k->messages_n;
    memcpy(p->targets, k->targets, sizeof p->targets);
    p->ask = *a;
    p->ask.code = p->code;
    p->ask.textures = mine;
    p->atomics = k->atomics;
    p->budget = BUDGET_FIRST;
    p->more = *bucket;
    *bucket = p;
    all->many++;
    pthread_mutex_lock(&all->lock);
    all->line[(all->first + all->waiting++) % COUNT(all->line)] = p;
    pthread_cond_broadcast(&all->changed);
    pthread_mutex_unlock(&all->lock);
  }
  if (g->always && !g->hasty && atomic_load(&p->state) == GPU_BEING_MADE) {
    pthread_mutex_lock(&all->lock);
    while (atomic_load(&p->state) == GPU_BEING_MADE) pthread_cond_wait(&all->changed, &all->lock);
    pthread_mutex_unlock(&all->lock);
  }
  p->scratch = own.each;
  p->scratch_at = own.at;
  p->numbers = own.numbers;
  return atomic_load(&p->state) == GPU_READY ? p : NULL;
}

// -------------------------------------------------------- is it worth it?

/**
 * Whoever was slower pays: what the GPU lost against the CPU is lent, and until the CPU has spent so many times as long on that program it has it
 * for itself. So trying costs a twentieth at the most, however slow the GPU is, and it's tried again all the same, as it may change (others'
 * threads take other ways).
 *
 * A try is some draws one after the other: at first pages come one by one, and a GPU that had nothing to do for a while is slow. (An Arc B580:
 * 7 to 8 ms for capsules4's rays after a pause of 30 ms or none, 17 to 21 after 300.)
 */
enum {
  TIMES_LENT = 20,
  /** So many draws in a row may be slower than the CPU, or it may lose so much, in ns of all workers'. */
  TRIES = 4,
  TOO_MUCH = 200000000,
};
bool gpu_program_worth(struct gpu *g, struct gpu_program *p, u64 threads, u32 workers) {
  if (g->always) return true;
  const double by_cpu = (double)threads * (double)atomic_load(&p->cpu);
  if (p->lent > 0) {
    p->lent -= by_cpu > 0 ? by_cpu : GPU_TRIP;
    return false;
  }
  return by_cpu == 0 || by_cpu / workers > GPU_TRIP;
}
bool gpu_program_was(struct gpu *g, struct gpu_program *p, u64 threads, u64 ns) {
  const float now = (float)ns / (float)threads, cpu = atomic_load(&p->cpu);
  const double lost = (double)ns - (double)threads * (double)cpu;
  p->whole = p->whole == 0 ? now : p->whole + (now - p->whole) / 4;
  if (g->always || cpu == 0) return true;
  p->lost = lost + p->lost > 0 ? lost + p->lost : 0;
  p->slower = lost > 0 ? p->slower + 1 : 0;
  if (p->slower < TRIES && p->lost < TOO_MUCH) return true;
  p->lent = TIMES_LENT * (p->lost > GPU_TRIP ? p->lost : GPU_TRIP);
  p->slower = 0;
  p->lost = 0;
  return false;
}

// -------------------------------------------------------------------- it

void gpu_start(struct card *c) {
  if (!c->o.gpu || c->gpu_none || c->gpu != NULL) return;
  struct gpu *const g = calloc(1, sizeof *g);
  if (g == NULL || (g->programs = calloc(1, sizeof *g->programs)) == NULL) bug("no memory");
  g->c = c;
  const char *const rule = getenv("GPU_RULE");
  g->hasty = rule != NULL && strcmp(rule, "ready") == 0;
  g->always = g->hasty || (rule != NULL && strcmp(rule, "always") == 0);
  const char *const says = getenv("GPU_SAYS");
  g->tells = says != NULL && strcmp(says, "draws") == 0;
  pthread_mutex_init(&g->programs->lock, NULL);
  pthread_cond_init(&g->programs->changed, NULL);
  sigset_t none, was;
  sigfillset(&none);
  pthread_sigmask(SIG_SETMASK, &none, &was);
  g->programs->made = pthread_create(&g->programs->maker, NULL, maker, g) == 0;
  pthread_sigmask(SIG_SETMASK, &was, NULL);
  if (!g->programs->made) bug("no thread to compile with");
  c->gpu = g;
}
struct gpu *gpu_of(struct card *c) {
  if (!c->o.gpu || c->gpu_none) return NULL;
  // (Whoever didn't have it start waits for it.)
  const bool waits = c->gpu == NULL || (c->gpu->always && !c->gpu->hasty);
  gpu_start(c);
  struct gpu *const g = c->gpu;
  struct gpu_programs *const a = g->programs;
  if (waits) {
    pthread_mutex_lock(&a->lock);
    while (atomic_load(&a->opened) == OPENING) pthread_cond_wait(&a->changed, &a->lock);
    pthread_mutex_unlock(&a->lock);
  }
  switch (atomic_load(&a->opened)) {
  case OPENING: return NULL;
  case REFUSED: c->gpu_none = true; return NULL;
  case OPEN: break;
  }
  if (gpu_device_lost(g->d) == NULL) return g;
  gpu_is_lost(g);
  return NULL;
}
void gpu_look(struct card *c) {
  if (c->gpu != NULL && atomic_load(&c->gpu->programs->opened) == OPEN) gpu_table_epoch(c->gpu->table);
}
void gpu_is_lost(struct gpu *g) {
  if (g->c->gpu_none) return;
  // (What it has isn't given back: nobody knows what it's still at.)
  g->c->gpu_none = true;
  fprintf(stderr, "b580: %s is lost (%s): shaders run on the CPU from now on\n", gpu_device_name(g->d),
          gpu_device_lost(g->d) != NULL ? gpu_device_lost(g->d) : "it has no memory left");
}
void gpu_free(struct gpu *g) {
  if (g == NULL) return;
  struct gpu_programs *const a = g->programs;
  pthread_mutex_lock(&a->lock);
  a->ends = true;
  pthread_cond_broadcast(&a->changed);
  pthread_mutex_unlock(&a->lock);
  pthread_join(a->maker, NULL);
  for (u32 i = 0; i < BUCKETS; i++)
    for (struct gpu_program *p = a->buckets[i], *more; p != NULL; p = more) {
      more = p->more;
      gpu_pipeline_free(g->d, p->pipeline);
      for (u32 n = 0; n < p->links_n; n++) gpu_pipeline_free(g->d, p->links[n].goes_on);
      free(p->links);
      free(p->messages);
      free(p->asked);
      free((void *)(uintptr_t)p->ask.textures);
      free(p->code);
      free(p);
    }
  if (a->texts != NULL) gpu_texts_free(a->texts);
  free(a);
  gpu_table_free(g->table);
  gpu_surfaces_free(g->surfaces);
  gpu_samplers_free(g->samplers);
  if (g->d != NULL) gpu_pipeline_free(g->d, g->pack);
  for (int n = 0; n < 2 && g->d != NULL; n++) {
    gpu_buffer_free(g->d, &g->rooms[n].near);
    gpu_buffer_free(g->d, &g->rooms[n].middle);
    gpu_buffer_free(g->d, &g->rooms[n].far);
    gpu_buffer_free(g->d, &g->rooms[n].scratch);
    gpu_buffer_free(g->d, &g->rooms[n].stopped);
    free(g->rooms[n].whose);
  }
  gpu_device_close(g->d);
  g->c->gpu = NULL;
  free(g);
}
void gpu_end(struct card *c) {
  if (c->gpu == NULL) return;
  // What it's at is waited for. But the thread that compiles may be at it for seconds yet: so the process ends without a word to the driver,
  // which would take apart what that thread uses.
  render_reset(c);
  fflush(NULL);
  _exit(0);
}
void gpu_summary(struct card *c) {
  const struct gpu *const g = c->gpu;
  if (g == NULL || atomic_load(&g->programs->opened) != OPEN) return;
  u32 kept, compiled;
  u64 ns;
  gpu_device_pipelines(g->d, &kept, &compiled, &ns);
  if (compiled + kept > 1) fprintf(stderr, "%u of its shaders were on disk, %u were compiled, in %.0f ms\n", kept, compiled, (double)ns / 1e6);
  if (g->dispatches == 0) return;
  fprintf(stderr, "the %s was at %llu dispatches for %.1f ms: %llu threads of shaders ended there, %llu the CPU ended, %llu it did all of; %.1f MiB were copied to it\n",
          gpu_device_name(g->d), (unsigned long long)g->dispatches, (double)g->ns / 1e6, (unsigned long long)g->ended,
          (unsigned long long)g->stopped, (unsigned long long)g->lost, (double)gpu_table_copied(g->table) / (double)MIB);
  gpu_times(g->d);
  if (g->shading != 0)
    fprintf(stderr, "pixels' threads were gathered in %.1f ms, shaded in %.1f, finished in %.1f\n", (double)g->gathering / 1e6, (double)g->shading / 1e6,
            (double)g->finishing / 1e6);
}
