// Tests of the render engine's parts that need no card, driver or QEMU: each is a name on the command line (tests/render.test.sh).
#include "../src/render.h"
#include <stdio.h>
#include <stdlib.h>

static int failures, checks;
#define OK(right, ...)                                 \
  do {                                                 \
    checks++;                                          \
    if (!(right) && failures++ < 20) printf(__VA_ARGS__), printf("\n"); \
  } while (0)

/** Where texels are, against Mesa's isl: tests/mesa/isl.c made the file. */
static void tiles(struct card *c, const char *path) {
  FILE *f = fopen(path, "r");
  if (f == NULL) {
    printf("no %s\n", path);
    failures++;
    return;
  }
  char line[400];
  struct surface s;
  bool good = false;
  while (fgets(line, sizeof line, f) != NULL) {
    if (line[0] == 'S') {
      u32 w[16];
      char *p = line + 1;
      for (int i = 0; i < 16; i++) w[i] = (u32)strtoul(p, &p, 16);
      good = surface_of(c, &s, w, "the test");
      OK(good, "a surface that isl made isn't taken: %s", line);
      continue;
    }
    u32 l, z, x, y, n;
    unsigned long long at;
    if (!good || sscanf(line, "%u %u %u %u %u %llx", &l, &z, &x, &y, &n, &at) != 6) continue;
    const u64 is = surface_at(&s, x, y, z, l, n, 0) - s.base;
    OK(is == at, "%s type %d tile %d %ux%ux%u pitch %u layer %u tail %u samples %u%s: level %u z %u (%u, %u) sample %u is at %llx, not %llx",
       s.format->name, s.type, s.tile, s.width, s.height, s.depth, s.pitch, s.layer, s.tail, s.samples, s.interleaved ? "i" : "", l, z, x, y, n,
       at, (unsigned long long)is);
  }
  fclose(f);
}

/** Compressed blocks, against Mesa's decoders: tests/mesa/blocks.c made the file. */
static void blocks(const char *path) {
  FILE *f = fopen(path, "r");
  if (f == NULL) {
    printf("no %s\n", path);
    failures++;
    return;
  }
  char line[600], hex[40];
  int number, at;
  while (fgets(line, sizeof line, f) != NULL) {
    if (sscanf(line, "%d %39s%n", &number, hex, &at) != 2) continue;
    const struct format *format = format_of((u32)number);
    u8 b[16] = {0};
    for (int i = 0; hex[i] != 0; i += 2) {
      unsigned v;
      sscanf(hex + i, "%2x", &v);
      b[i / 2] = (u8)v;
    }
    for (const char *p = line + at;;) {
      int which, used;
      float w[4];
      if (sscanf(p, " %d %f %f %f %f%n", &which, &w[0], &w[1], &w[2], &w[3], &used) != 5) break;
      p += used;
      union texel t;
      block_decode(format, b, (u32)which % 4, (u32)which / 4, &t);
      bool same = true;
      for (int i = 0; i < 4; i++) {
        const float off = t.f[i] - w[i], most_off = 0.0085f * (1 + (w[i] < 0 ? -w[i] : w[i]));
        same &= (off < most_off && off > -most_off) || t.f[i] == w[i];
      }
      OK(same, "%s %s texel %d is %g %g %g %g, not %g %g %g %g", format->name, hex, which, (double)t.f[0], (double)t.f[1], (double)t.f[2],
         (double)t.f[3], (double)w[0], (double)w[1], (double)w[2], (double)w[3]);
    }
  }
  fclose(f);
}
/** Every format's texels: what's written is read again as the nearest there is. */
static void texels(void) {
  for (u32 i = 0; i < FORMATS_COUNT; i++) {
    const struct format *f = &FORMATS[i];
    if (f->codec != PLAIN || f->bits % 8 != 0 || f->c[0].type == CH_NONE || f->c[0].type == CH_RAW || f->spread != SPREAD_NONE) continue;
    for (int k = 0; k < 40; k++) {
      u8 bytes[32] = {0}, again[32] = {0};
      for (u32 b = 0; b < f->bits / 8u; b++) bytes[b] = (u8)rand();
      union texel t, u;
      texel_decode(f, bytes, &t);
      texel_encode(f, &t, again, 15);
      texel_decode(f, again, &u);
      for (int c = 0; c < 4; c++) {
        const float far = t.f[c] - u.f[c], size = 1e-5f * (1 + (t.f[c] < 0 ? -t.f[c] : t.f[c]));
        OK(t.u[c] == u.u[c] || (t.f[c] != t.f[c] && u.f[c] != u.f[c]) || (format_is_float(f) && far < size && far > -size),
           "%s: component %d is %g, and then %g", f->name, c, (double)t.f[c], (double)u.f[c]);
      }
    }
  }
}

/** (main.c has it, which isn't in here.) */
void card_reset(struct card *c) {}
void work_add(struct card *c, bool (*f)(struct card *c)) {}

int main(int n, char **args) {
  static struct card card;
  struct card *c = &card;
  now_ns(c);
  surfaces_new();
  if (n == 3 && strcmp(args[1], "tiles") == 0) tiles(c, args[2]);
  else if (n == 3 && strcmp(args[1], "blocks") == 0) blocks(args[2]);
  else if (n == 2 && strcmp(args[1], "texels") == 0) texels();
  else {
    printf("usage: render tiles FILE | blocks FILE | texels\n");
    return 2;
  }
  printf("%s: %d checks, %d failed\n", args[1], checks, failures);
  return failures == 0 ? 0 : 1;
}
