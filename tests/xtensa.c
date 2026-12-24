// The Xtensa GuC's code is for: its translation has to do what the interpreter
// does, with code by chance; and both what QEMU's Xtensa does, if there's a
// qemu-xtensa. FUZZ_MS and FUZZ_SEED as for tests/fuzz.c.
#include "../src/xtensa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int wrong;
#define check(ok, ...) ((ok) ? (void)0 : (wrong++, printf("  " __VA_ARGS__), printf("\n")))

static u64 seed = 1;
static u32 chance(void) {
  seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
  return (u32)(seed * 0x2545f4914f6cdd1dull >> 32);
}
static u32 below(u32 n) { return chance() % n; }
static u64 now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}

/** Memory at 10000: what runs, what it reads and writes; the rest is the bus's. */
enum { AT = 0x10000, BYTES = 0x8000 };
struct side {
  struct xt *x;
  _Alignas(4096) u8 memory[BYTES];
  /** What the bus was asked, as one number. */
  u64 asked;
};
static bool bus_load(void *arg, u32 at, u32 n, u32 *v) {
  struct side *s = arg;
  s->asked = (s->asked ^ at ^ n) * 0x100000001b3ull;
  *v = (at * 0x9e3779b1u) >> (32 - n * 8);
  return at >> 28 != 0xd;
}
static bool bus_store(void *arg, u32 at, u32 n, u32 v) {
  struct side *s = arg;
  s->asked = (s->asked ^ at ^ v ^ n << 8) * 0x100000001b3ull;
  // A device may interrupt by being written.
  if (at >> 28 == 0xe) xt_interrupt(s->x, v % 32, at & 4);
  return at >> 28 != 0xd;
}
static struct side *side(bool jit) {
  struct side *s = aligned_alloc(4096, (sizeof *s + 4095) & ~4095ull);
  memset(s, 0, sizeof *s);
  s->x = xt_new(&XT_GUC, (struct xt_bus){bus_load, bus_store, s, NULL}, jit);
  xt_map(s->x, AT, BYTES, s->memory, true);
  return s;
}
static void side_end(struct side *s) {
  xt_free(s->x);
  free(s);
}

/** An instruction by chance that's one this knows, 2 or 3 bytes. */
static u32 instruction(u8 *to) {
  static struct side *s;
  if (s == NULL) s = side(false);
  for (;;) {
    const u32 w = chance();
    struct xt_insn i;
    memcpy(s->memory, &w, 4);
    xt_decode(s->x, AT, &i);
    if (i.op == X_UNKNOWN || i.op == X_BREAK || i.op == X_WAITI) continue;
    if (i.op >= X_ENDS && below(20) != 0) continue;
    if ((i.op == X_RSR || i.op == X_WSR || i.op == X_XSR) && i.imm != 3 && i.imm != 228 && i.imm != 230 && i.imm != 226) continue;
    if (i.op == X_NOP && below(8) != 0) continue;
    memcpy(to, &w, i.n);
    return i.n;
  }
}

static bool same(const struct side *a, const struct side *b) {
  const struct xt *x = a->x, *y = b->x;
  return memcmp(x->a, y->a, sizeof x->a) == 0 && x->pc == y->pc && x->sar == y->sar && x->ps == y->ps && x->done == y->done &&
         x->intenable == y->intenable && x->interrupt == y->interrupt && x->exccause == y->exccause &&
         x->excvaddr == y->excvaddr && memcmp(x->epc, y->epc, sizeof x->epc) == 0 && a->asked == b->asked &&
         (x->stopped == NULL) == (y->stopped == NULL) && memcmp(a->memory, b->memory, BYTES) == 0;
}
static u64 one_by_chance(void) {
  struct side *a = side(false), *b = side(true);
  check(b->x->jit != NULL, "there's no translation on this computer");
  for (u32 at = 0; at < BYTES - 4;) at += instruction(a->memory + at);
  // The vectors: on behind what failed; back from an interrupt, which is over.
  static const u8 EXCEPTION[] = {0x20, 0xd1, 0x13, 0x20, 0xb1, 0x03, 0x22, 0xc2, 0x03, 0x20, 0xb1, 0x13, 0x20, 0xd1, 0x03, 0x00, 0x30, 0x00};
  static const u8 LEVEL2[] = {0x20, 0xd2, 0x13, 0x20, 0xe2, 0x03, 0x20, 0xe3, 0x13, 0x20, 0xd2, 0x03, 0x10, 0x32, 0x00};
  memcpy(a->memory + 0x400 + XT_GUC.exception, EXCEPTION, sizeof EXCEPTION);
  memcpy(a->memory + 0x400 + XT_GUC.level[2], LEVEL2, sizeof LEVEL2);
  memcpy(b->memory, a->memory, BYTES);
  const u32 start = AT + 0x1000 + below(0x1000);
  u32 r[16];
  for (int i = 0; i < 16; i++) {
    const u32 kind = below(8);
    r[i] = kind < 5 ? AT + (below(BYTES) & ~3u) : kind == 5 ? below(100) : kind == 6 ? 0xe0000000 + below(256) * 4 : chance();
  }
  for (int k = 0; k < 2; k++) {
    struct xt *x = k == 0 ? a->x : b->x;
    xt_reset(x, start);
    x->vecbase = AT + 0x400;
    x->ps = XT_PS_USER;
    x->intenable = 0xffff;
    memcpy(x->a, r, sizeof r);
  }
  for (int turn = 0; turn < 40; turn++) {
    const u32 n = below(3) == 0 ? below(100) : below(5000);
    const u64 did = xt_run(a->x, n), did_too = xt_run(b->x, n);
    if (did != did_too || !same(a, b)) {
      check(false, "seed %llx, turn %d: at %08x and %08x after %llu and %llu", (unsigned long long)seed, turn, a->x->pc, b->x->pc,
            (unsigned long long)a->x->done, (unsigned long long)b->x->done);
      for (int i = 0; i < 16; i++)
        if (a->x->a[i] != b->x->a[i]) printf("    a%d: %08x, translated %08x\n", i, a->x->a[i], b->x->a[i]);
      break;
    }
    if (a->x->stopped != NULL) break;
    const u32 which = below(32);
    const bool on = below(2);
    xt_interrupt(a->x, which, on), xt_interrupt(b->x, which, on);
  }
  const u64 done = a->x->done;
  side_end(a), side_end(b);
  return done;
}

// ------------------------------------------------------------ against QEMU

enum { ELF = 0x10000000, ELF_BYTES = 0x100000, OUT = 0x80000, SCRATCH = 0xf0000 };
/** A program that calculates by chance and writes what comes out. The same bytes run here and there. */
static u32 program(u8 *m) {
  static struct side *s;
  if (s == NULL) s = side(false);
  u32 at = 0x100, literals = 0, out = 0;
#define PUT(w, n) (memcpy(m + at, &(u32){w}, n), at += (n))
  while (at < 0x38000) {
    // A pool of constants, jumped over (it has to be before what loads them): a2 to a15, and where they go.
    while (at % 4 != 0) PUT(0xf03d, 2), at += at % 4 == 1 ? 1 : 0;
    const u32 pool = 16 * 4;
    PUT((pool + 4 - 4) << 6 | 6, 3), at++;
    literals = at;
    for (u32 i = 0; i < 16; i++) {
      const u32 kind = below(6);
      PUT(kind == 0 ? below(70) : kind == 1 ? 0u - below(70) : kind == 2 ? 0x80000000u - below(2) : chance(), 4);
    }
    memcpy(m + literals + 4, &(u32){ELF + SCRATCH + 512}, 4);
    for (u32 i = 1; i < 16; i++) PUT((((literals + i * 4 - ((at + 3) & ~3u)) / 4) & 0xffff) << 8 | i << 4 | 1, 3);
    // SSR or SSL. (After SSL or SSA8B QEMU 11.1.4 has SRL and SRA shift by SAR's lower five bits: by 0 if it's 32, which takes all
    // of a register out. So those aren't compared there.)
    bool by_left = below(2);
    PUT(0x400000 | (2 + below(14)) << 8 | (u32)by_left << 12, 3);
    for (int k = 0; k < 12;) {
      const u32 w = chance();
      struct xt_insn i;
      memcpy(s->memory, &w, 4);
      xt_decode(s->x, AT, &i);
      // (QEMU's have no SALT, SALTU, MULUH and MULSH. A shift by 32 is no SLLI.)
      const bool sums = (i.op > X_NOP && i.op <= X_MUL16S) || (i.op >= X_MIN && i.op <= X_NSAU) || i.op == X_NSA ||
                        i.op == X_CLAMPS || i.op == X_SSA8B;
      const bool memory = i.op >= X_L8UI && i.op <= X_S32I, branches = i.op >= X_BEQZ && i.op <= X_BBSI && i.n == 3;
      if (!(sums || memory || branches) || (i.op == X_SLLI && i.imm == 32)) continue;
      if (by_left && (i.op == X_SRL || i.op == X_SRA)) continue;
      // a1 stays where the memory is.
      if (i.r == 1 || i.t == 1) continue;
      if (i.op >= X_SSL && i.op <= X_SSAI) by_left = i.op == X_SSL;
      if (i.op == X_SSA8B) by_left = true;
      if (memory) {
        const u32 size = i.op == X_L8UI || i.op == X_S8I ? 1 : i.op == X_L32I || i.op == X_S32I ? 4 : 2;
        if (i.imm % size != 0) continue;
        PUT(i.n == 2 ? (w & 0xf0ff) | 0x100 : (w & 0xfff0ff) | 0x100, i.n);
      } else if (branches) {
        // Over the next one, which is three bytes: MOVI.
        if ((i.op >= X_BEQZ && i.op <= X_BGEZ)) PUT((w & 0xfff) | 2 << 12, 3);
        else PUT((w & 0xffff) | 2 << 16, 3);
        PUT(0x00a002 | below(16) << 8 | (2 + below(14)) << 4 | below(256) << 16, 3);
      } else
        PUT(w & 0xffffff, i.n);
      k++;
    }
    // A division, whose divisor isn't 0: OR with what a1 is.
    const u32 r = 2 + below(14), d = 2 + below(14), q = 2 + below(14);
    PUT(0x200000 | d << 12 | d << 8 | 1 << 4, 3);
    PUT((0xc0 | below(4) << 4) << 16 | 2 << 16 | r << 12 | q << 8 | d << 4, 3);
    // Out go all registers but a0, which is where to, and in the end SAR instead of it.
    while (at % 4 != 0) PUT(0xf03d, 2), at += at % 4 == 1 ? 1 : 0;
    PUT(8 / 4 * 4 << 6 | 6, 3), at++;
    PUT(ELF + OUT + out, 4), PUT(0, 4);
    PUT((((at - 8 - ((at + 3) & ~3u)) / 4) & 0xffff) << 8 | 0 << 4 | 1, 3);
    for (u32 i = 2; i < 16; i++) PUT(0x006002 | i << 4 | i << 16, 3);
    PUT(0x030300 | 2 << 4, 3), PUT(0x006002 | 2 << 4, 3);
    out += 64;
  }
  while (at % 4 != 0) PUT(0xf03d, 2), at += at % 4 == 1 ? 1 : 0;
  PUT(16 << 6 | 6, 3), at++;
  literals = at;
  PUT(13, 4), PUT(ELF + OUT, 4), PUT(out, 4), PUT(118, 4);
  static const u8 INTO[4] = {2, 3, 4, 2};
#define LITERAL(i) PUT((((literals + (i) * 4 - ((at + 3) & ~3u)) / 4) & 0xffff) << 8 | INTO[i] << 4 | 1, 3)
  LITERAL(0), LITERAL(1), LITERAL(2), PUT(0x01a062, 3), PUT(0x005000, 3); // write(1, OUT, n)
  LITERAL(3), PUT(0x00a062, 3), PUT(0x005000, 3);                         // exit(0)
  return out;
}

static bool no_load(void *arg, u32 at, u32 n, u32 *v) { return false; }
static bool no_store(void *arg, u32 at, u32 n, u32 v) { return false; }

static u32 against_qemu(void) {
  static _Alignas(4096) u8 m[ELF_BYTES], mine[2][ELF_BYTES], theirs[ELF_BYTES];
  memset(m, 0, sizeof m);
  const u32 bytes = program(m);
  // An ELF file of one piece, for Xtensa (94), little-endian.
  static u8 file[4096 + ELF_BYTES];
  memset(file, 0, 4096);
  static const u32 HEAD[13] = {0x464c457f, 0x00010101, 0, 0, 94 << 16 | 2, 1, ELF + 0x100, 52, 0, 0x300, 32 << 16 | 52, 1};
  static const u32 PIECE[8] = {1, 4096, ELF, ELF, ELF_BYTES, ELF_BYTES, 7, 4096};
  memcpy(file, HEAD, sizeof HEAD), memcpy(file + 52, PIECE, sizeof PIECE), memcpy(file + 4096, m, ELF_BYTES);
  mkdir("tmp", 0777);
  FILE *f = fopen("tmp/xtensa.elf", "wb");
  if (f == NULL) return 0;
  fwrite(file, sizeof file, 1, f), fclose(f);
  chmod("tmp/xtensa.elf", 0755);
  FILE *q = popen("qemu-xtensa -cpu ${XTENSA_CPU:-de212} tmp/xtensa.elf", "r");
  const size_t got = fread(theirs, 1, sizeof theirs, q);
  const int how = pclose(q);
  check(how == 0 && got == bytes, "QEMU's gives %zu bytes of %u, and ends with %x", got, bytes, how);
  if (how != 0 || got != bytes) return 0;
  for (int jit = 0; jit < 2; jit++) {
    memcpy(mine[jit], m, sizeof m);
    struct xt *x = xt_new(&XT_GUC, (struct xt_bus){no_load, no_store, NULL, NULL}, jit);
    xt_map(x, ELF, ELF_BYTES, mine[jit], true);
    xt_reset(x, ELF + 0x100);
    // (The system call is an exception, where it stops as it's in one already.)
    xt_run(x, 10000000);
    check(x->exccause == 0 && x->stopped != NULL && x->a[2] == 13, "%s: it ends at %08x: %s", jit ? "translated" : "interpreted",
          x->pc, x->stopped);
    xt_free(x);
    for (u32 i = 0; i < bytes; i += 4)
      if (memcmp(mine[jit] + OUT + i, theirs + i, 4) != 0) {
        check(false, "%s, program %u's a%u is %08x, QEMU's %08x", jit ? "translated" : "interpreted", i / 64, i / 4 % 16,
              *(u32 *)(mine[jit] + OUT + i), *(u32 *)(theirs + i));
        break;
      }
  }
  return bytes / 64;
}

int main(void) {
  const char *ms = getenv("FUZZ_MS"), *seed_ = getenv("FUZZ_SEED");
  seed = (seed_ != NULL ? strtoull(seed_, NULL, 0) : 1) * 0x9e3779b97f4a7c15ull | 1;
  const u64 end = now() + (ms != NULL ? strtoull(ms, NULL, 0) : 2000);
  u64 done = 0, programs = 0;
  do done += one_by_chance(), programs++;
  while (now() < end && wrong == 0);
  printf("  %llu programs by chance, %llu instructions\n", (unsigned long long)programs, (unsigned long long)done);
  if (system("command -v qemu-xtensa > /dev/null") == 0) {
    u32 n = 0;
    for (int i = 0; i < 8 && wrong == 0; i++) n += against_qemu();
    printf("  %u sequences as QEMU's Xtensa does them\n", n);
  }
  return wrong != 0;
}
