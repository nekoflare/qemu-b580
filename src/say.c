// What's said of a driver's mistakes. The same words are said once, and
// counted: a driver that polls a register that sleeps would fill the screen.
// Once a guest is gone, or starts anew, all that is said again. (With a lock,
// as a draw's pixels are several threads' work.)
#include "b580.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SAID = 4096, PLACES = 4 * SAID, WORDS = 400 };
struct one {
  char *words;
  enum kind kind;
  u64 times;
};
struct said {
  struct one all[SAID];
  int n;
  /** Where in `all`, + 1, by what the words hash to, or in the places after that one. */
  u16 places[PLACES];
  /** What came when there was no room left: only counted. */
  u64 more;
};

static const char *const KINDS[] = {
    [WRONG] = "WRONG", [DANGER] = "DANGER", [UNKNOWN] = "unknown", [NOTE] = "note"};
static const char *const COLORS[] = {
    [WRONG] = "\033[31m", [DANGER] = "\033[1;37;41m", [UNKNOWN] = "\033[33m", [NOTE] = "\033[2m"};

static void tell(struct card *c, enum kind kind, const char *words, const char *fmt) {
  if (c->said == NULL) c->said = calloc(1, sizeof *c->said);
  struct said *s = c->said;
  u32 hash = 2166136261u + kind;
  for (const char *w = words; *w != 0; w++) hash = (hash ^ (u8)*w) * 16777619u;
  u32 place = hash % PLACES;
  for (; s->places[place] != 0; place = (place + 1) % PLACES) {
    struct one *o = &s->all[s->places[place] - 1];
    if (o->kind != kind || strcmp(o->words, words) != 0) continue;
    o->times++;
    return;
  }
  if (s->n == SAID) {
    if (s->more++ == 0) fprintf(stderr, "             (so much was said that the rest is only counted)\n");
  } else {
    s->all[s->n++] = (struct one){strdup(words), kind, 1};
    s->places[place] = (u16)s->n;
  }
  if (s->more > 0 && !((c->o.fatal >> kind) & 1)) return;
  static int colored = -1;
  if (colored < 0) colored = getenv("NO_COLOR") == NULL && getenv("TERM") != NULL;
  fprintf(stderr, "%12.6f %s%s%s %s\n", (double)now_ns(c) / 1e9, colored ? COLORS[kind] : "",
          KINDS[kind], colored ? "\033[0m" : "", words);
  // (Some are put together of several strings, and have "%s" here for what's in them.)
  explain(c, explains(fmt) ? fmt : words);
  if ((c->o.fatal >> kind) & 1 && !c->stopped) {
    c->stopped = true;
    fprintf(stderr, "             the card stops here (--fatal)\n");
  }
}

static _Thread_local bool quiet;
static _Thread_local u32 unsaid;
void say_quiet(bool on) { quiet = on, unsaid = 0; }
u32 say_unsaid(void) { return unsaid; }

void say(struct card *c, enum kind kind, const char *fmt, ...) {
  if (quiet) {
    unsaid++;
    return;
  }
  if (kind == NOTE && !c->o.verbose) return;
  char words[WORDS];
  va_list args;
  va_start(args, fmt);
  vsnprintf(words, sizeof words, fmt, args);
  va_end(args);
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&lock);
  tell(c, kind, words, fmt);
  pthread_mutex_unlock(&lock);
}

void say_summary(struct card *c, bool always) {
  if (c->threads > 0)
    fprintf(stderr, "it drew %llu times, and ran %llu threads of shaders, %llu instructions in all\n", (unsigned long long)c->draws,
            (unsigned long long)c->threads, (unsigned long long)c->instructions);
  struct said *s = c->said;
  if (s == NULL || s->n == 0) {
    if (always) fprintf(stderr, "nothing was wrong\n");
    return;
  }
  int kinds[4] = {0};
  for (int i = 0; i < s->n; i++) kinds[s->all[i].kind]++;
  fprintf(stderr, "said in all: %d wrong, %d dangerous, %d unknown\n", kinds[WRONG], kinds[DANGER],
          kinds[UNKNOWN]);
  for (int i = 0; i < s->n; i++)
    if (s->all[i].times > 1 && s->all[i].kind != NOTE)
      fprintf(stderr, "  %8llu times: %s\n", (unsigned long long)s->all[i].times, s->all[i].words);
  if (s->more > 0) fprintf(stderr, "  and %llu more\n", (unsigned long long)s->more);
}
void say_forget(struct card *c) {
  c->draws = c->threads = c->instructions = 0;
  c->incoherent = 0;
  struct said *s = c->said;
  if (s == NULL) return;
  for (int i = 0; i < s->n; i++) free(s->all[i].words);
  memset(s, 0, sizeof *s);
}

_Noreturn void bug(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  fprintf(stderr, "b580: a bug of the card's own: ");
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
  va_end(args);
  abort();
}
