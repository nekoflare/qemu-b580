// What's said of a driver's mistakes. The same words are said once, and
// counted: a driver that polls a register that sleeps would fill the screen.
// (With a lock, as a draw's pixels are several threads' work.)
#include "b580.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SAID = 4096, WORDS = 400 };
struct one {
  char *words;
  enum kind kind;
  u64 times;
};
struct said {
  struct one all[SAID];
  int n;
};

static const char *const KINDS[] = {
    [WRONG] = "WRONG", [DANGER] = "DANGER", [UNKNOWN] = "unknown", [NOTE] = "note"};
static const char *const COLORS[] = {
    [WRONG] = "\033[31m", [DANGER] = "\033[1;37;41m", [UNKNOWN] = "\033[33m", [NOTE] = "\033[2m"};

static void tell(struct card *c, enum kind kind, const char *words) {
  if (c->said == NULL) c->said = calloc(1, sizeof *c->said);
  struct said *s = c->said;
  for (int i = 0; i < s->n; i++)
    if (s->all[i].kind == kind && strcmp(s->all[i].words, words) == 0) {
      s->all[i].times++;
      return;
    }
  if (s->n < SAID) s->all[s->n++] = (struct one){strdup(words), kind, 1};
  static int colored = -1;
  if (colored < 0) colored = getenv("NO_COLOR") == NULL && getenv("TERM") != NULL;
  fprintf(stderr, "%12.6f %s%s%s %s\n", (double)now_ns(c) / 1e9, colored ? COLORS[kind] : "",
          KINDS[kind], colored ? "\033[0m" : "", words);
  if ((c->o.fatal >> kind) & 1 && !c->stopped) {
    c->stopped = true;
    fprintf(stderr, "             the card stops here (--fatal)\n");
  }
}

void say(struct card *c, enum kind kind, const char *fmt, ...) {
  if (kind == NOTE && !c->o.verbose) return;
  char words[WORDS];
  va_list args;
  va_start(args, fmt);
  vsnprintf(words, sizeof words, fmt, args);
  va_end(args);
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&lock);
  tell(c, kind, words);
  pthread_mutex_unlock(&lock);
}

void say_summary(struct card *c) {
  struct said *s = c->said;
  if (s == NULL) return;
  int kinds[4] = {0};
  for (int i = 0; i < s->n; i++) kinds[s->all[i].kind]++;
  fprintf(stderr, "said in all: %d wrong, %d dangerous, %d unknown\n", kinds[WRONG], kinds[DANGER],
          kinds[UNKNOWN]);
  for (int i = 0; i < s->n; i++)
    if (s->all[i].times > 1 && s->all[i].kind != NOTE)
      fprintf(stderr, "  %8llu times: %s\n", (unsigned long long)s->all[i].times, s->all[i].words);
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
