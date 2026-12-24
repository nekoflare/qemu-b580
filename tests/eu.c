// The execution unit: arithmetic of sixteen lanes at once against that of one
// lane after the other, on instructions made at random; and shaders of a few
// instructions each (eu_code.txt), with what has to come of them.
//
//   eu                all of it
//   eu N              with N instructions at random (EU_SEED=N: others)
//   eu speed          how many instructions a second it does
//   eu N NAME         only shaders whose name has that in it
#include "../src/eu.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures, checks;
static char last[400];
/** Of the shader that runs: what it's to say, and which of that was said. */
static char expected[4][100];
static u32 expected_n, matched;
static bool listening;
static void check(bool good, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/** (The card's own say() would need the card.) */
void say(struct card *c, enum kind kind, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vsnprintf(last, sizeof last, fmt, args);
  va_end(args);
  if (!listening) return;
  for (u32 n = 0; n < expected_n; n++) {
    if (strstr(last, expected[n]) == NULL) continue;
    matched |= BIT(n);
    return;
  }
  check(false, "it says: %s", last);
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

static void check(bool good, const char *fmt, ...) {
  checks++;
  if (good || failures++ > 20) return;
  va_list args;
  va_start(args, fmt);
  printf("eu: ");
  vprintf(fmt, args);
  putchar('\n');
  va_end(args);
}

// ---------------------------------------------------------------- memory

struct region {
  u64 at, size;
  u8 *bytes;
};
static struct region regions[16];
static u32 regions_n;
static u8 *region(u64 at, u64 size) {
  struct region *r = &regions[regions_n++];
  *r = (struct region){at, size, aligned_alloc(PAGE, size)};
  memset(r->bytes, 0, size);
  return r->bytes;
}
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  for (u32 n = 0; n < regions_n; n++) {
    const struct region *r = &regions[n];
    if (va < r->at || va >= r->at + r->size) continue;
    *left = r->at + r->size - va;
    return r->bytes + (va - r->at);
  }
  return NULL;
}
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault) {
  u64 left;
  u32 pat;
  const u8 *from = space_at(c, s, va, &left, &pat, false, who);
  if (from == NULL || left < n) {
    *fault = va;
    return false;
  }
  memcpy(to, from, n);
  return true;
}

// ------------------------------------------------------- one way and the other

static u64 seed = 1;
static u32 any(u32 below) {
  seed = seed * 6364136223846793005ull + 1442695040888963407ull;
  return (u32)((seed >> 33) % below);
}
static u32 bits32(void) { return any(1u << 16) << 16 | any(1u << 16); }
/** Numbers of all sorts, many of which are where something begins or ends. */
static u32 number(u32 type) {
  static const u32 FLOATS_THERE[] = {0,          0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x00000001,
                                     0x007fffff, 0x00800000, 0x7f7fffff, 0x4f000000, 0xcf000000, 0x4f800000, 0x3f000000, 0x40200000,
                                     0x477fe000, 0x477ff000, 0x33800000, 0x38800000, 0x387fc000, 0x3effffff, 0x4b000001, 0x42ff0000};
  static const u32 WHOLE_ONES[] = {0, 1, ONES, 0x7fffffff, 0x80000000, 0x8000, 0x7fff, 0xffff, 0x80, 0x7f, 0xff, 31, 32, 33, 0x10000};
  const u32 how = any(4);
  if (type == HF && how < 3) {
    const u16 a = (u16)(how == 0 ? any(65536) : 0x3000 + any(0x2000));
    return a | (u32)(how == 0 ? any(65536) : 0x3000 + any(0x2000)) << 16;
  }
  if (type_float(type)) return how == 0 ? FLOATS_THERE[any(COUNT(FLOATS_THERE))] : how == 1 ? bits32() : (0x3c000000 + any(0x08000000)) | any(2) << 31;
  return how == 0 ? WHOLE_ONES[any(COUNT(WHOLE_ONES))] : how == 1 ? any(1000) : bits32();
}

/** One made at random, that the hardware would take. */
static bool make(struct inst *i) {
  static const u8 OPS[] = {OP_ADD,  OP_ADD,  OP_MUL,  OP_MUL, OP_MAD,  OP_MAD,  OP_MOV,  OP_MOV, OP_MOV,  OP_MOV,  OP_SEL,  OP_SEL,
                           OP_CMP,  OP_CMP,  OP_AND,  OP_OR,  OP_XOR,  OP_NOT,  OP_SHL,  OP_SHR, OP_ASR,  OP_FRC,  OP_RNDD, OP_RNDU,
                           OP_RNDZ, OP_RNDE, OP_MATH, OP_BFE, OP_BFI1, OP_BFI2, OP_BFN,  OP_LZD, OP_FBL,  OP_CBIT, OP_CSEL, OP_BFREV,
                           OP_ADD3, OP_MAC,  OP_AVG,  OP_ROL, OP_ROR,  OP_MACL, OP_MACL, OP_MACH};
  static const u8 TYPES[] = {F, F, F, F, F, F, UD, UD, UD, D, D, D, UW, W, HF, HF, UB, B, UQ, Q, BF};
  static const u8 FUNCTIONS[] = {M_INV, M_LOG, M_EXP, M_SQRT, M_RSQ, M_SIN, M_COS};
  *i = (struct inst){.op = OPS[any(COUNT(OPS))], .bytes = 16};
  u32 sources;
  i->form = eu_form(i->op, &sources);
  i->sources = (u8)sources;
  i->lanes = (u8)(any(3) == 0 ? 1u << any(6) : any(4) == 0 ? 1 : any(3) == 0 ? 32 : 16);
  if (i->lanes <= 16 && any(8) == 0) i->first = 16;
  i->saturate = any(6) == 0;
  if (i->op == OP_CMP || i->op == OP_CSEL || any(6) == 0) i->cond = (u8)(1 + any(6));
  if (i->cond != C_NONE && any(12) == 0) i->cond = any(2) ? C_U : C_O;
  if (i->op == OP_SEL) {
    if (any(2)) i->cond = C_NONE, i->predicate = P_NORMAL;
    else i->cond = any(2) ? C_GE : C_L;
  } else if (any(4) == 0) i->predicate = (u8)(1 + any(3));
  i->inverse = any(2);
  i->flag = (u8)(i->lanes == 32 || i->first ? any(4) * 2 : any(8));
  if (i->op == OP_MATH) i->function = FUNCTIONS[any(COUNT(FUNCTIONS))];
  if (i->op == OP_BFN) i->function = (u8)any(256);
  // (32 bits by 32 are two instructions, by way of the accumulator.)
  const bool half = i->op == OP_MACL || i->op == OP_MACH || (i->op == OP_MUL && any(4) == 0);
  if (half && any(4)) i->cond = C_NONE, i->saturate = false;
  const u32 common = half ? any(2) ? UD : D : TYPES[any(COUNT(TYPES))];
  struct operand *all[4] = {&i->dst, &i->src[0], &i->src[1], &i->src[2]};
  for (u32 k = 0; k <= sources; k++) {
    struct operand *o = all[k];
    o->type = (u8)(any(4) ? common : TYPES[any(COUNT(TYPES))]);
    const u32 size = type_size(o->type);
    o->file = GRF;
    o->nr = (u8)(10 + any(12) * 2);
    o->sub = (u8)(any(2) ? 0 : any(64) / size * size);
    if (k == 0) {
      o->hstride = (u8)(any(3) ? 1 : 1u << any(3));
      if (half && i->op == OP_MUL) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(2)), o->sub = 0, o->hstride = 1;
      else if (any(6) == 0) o->file = ARF, o->nr = A_NULL << 4, o->sub = 0;
      else if (any(8) == 0) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(4) * 2);
      continue;
    }
    o->negate = any(6) == 0;
    o->abs = any(8) == 0;
    if (any(6) == 0 && k != 2) {
      o->file = IMM;
      o->negate = o->abs = false;
      if (any(4) == 0 && sources < 3) o->type = type_float(o->type) ? VF : any(2) ? V : UV;
      o->imm = number(o->type);
      if (size == 2) o->imm = (o->imm & 0xffff) * 0x10001;
      continue;
    }
    if (any(10) == 0) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(4) * 2);
    const u32 how = any(4);
    if (how == 0 || i->lanes == 1) o->vstride = 0, o->width = 1, o->hstride = 0;
    else if (how == 1) {
      const u8 rows[][3] = {{8, 8, 1}, {1, 4, 0}, {4, 2, 2}, {2, 2, 1}, {16, 8, 2}, {4, 4, 1}, {0, 4, 1}, {8, 4, 2}};
      const u32 r = any(COUNT(rows));
      o->vstride = rows[r][0], o->width = rows[r][1], o->hstride = rows[r][2];
    } else o->vstride = (u8)(any(3) ? 1 : 1u << any(4)), o->width = 1, o->hstride = 0;
  }
  return eu_refuses(i, 128) == NULL;
}

static bool same_numbers(u32 type, u32 a, u32 b) {
  if (a == b) return true;
  // (One that's none is as good as another.)
  if (type == F) return (a & 0x7fffffff) > 0x7f800000 && (b & 0x7fffffff) > 0x7f800000;
  return false;
}
static void compare(struct step *s, struct thread *before, u32 mask, const char *which) {
  static struct thread a, b;
  a = b = *before;
  const u32 was = eu_enter(before->cr0, false);
  eu_slow(&a, s, mask);
  s->run(&b, s, mask);
  eu_leave(was);
  char text[200];
  for (u32 at = 0; at < ARF0 + ADDRESS; at += 4) {
    // (What accumulators have beyond 32 bits is only of integers there.)
    if (at >= ARF0 + ACC_HIGH && at < ARF0 + ACC_HIGH + 128 && type_float(s->i.dst.type)) continue;
    u32 x, y;
    memcpy(&x, registers(&a) + at, 4);
    memcpy(&y, registers(&b) + at, 4);
    bool same = same_numbers(s->i.dst.type, x, y);
    if (!same && (s->i.dst.type == HF || s->i.dst.type == BF)) {
      const u32 none = s->i.dst.type == HF ? 0x7c00 : 0x7f80;
      same = true;
      for (u32 h = 0; h < 32; h += 16) {
        const u32 p = x >> h & 0xffff, q = y >> h & 0xffff;
        same &= p == q || ((p & 0x7fff) > none && (q & 0x7fff) > none);
      }
    }
    if (same) continue;
    eu_text(&s->i, text, sizeof text);
    check(false, "%s: %s, lanes %x: byte %u of all registers has %08x, not %08x", which, text, mask, at, y, x);
    if (getenv("SHOW") != NULL)
      for (u32 k = 0; k < s->i.sources; k++) {
        const i32 p = s->i.src[k].file == IMM ? -1 : eu_lane(before, &s->i, &s->i.src[k], true, 0);
        u32 v = 0;
        if (p >= 0) memcpy(&v, registers(before) + p, type_size(s->i.src[k].type) & 7);
        printf("    lane 0's source %u: %08x, cr0 %x\n", k, v, before->cr0);
      }
    return;
  }
  check(true, " ");
}
static void both_ways(u32 many) {
  static struct thread t;
  u32 fast = 0, of[128] = {0};
  for (u32 n = 0; n < many; n++) {
    struct step s = {0};
    if (!make(&s.i)) continue;
    s.all = s.i.lanes == 32 ? ONES : BIT(s.i.lanes) - 1;
    memset(&t, 0, sizeof t);
    t.grfs = 128;
    t.cr0 = any(3) == 0 ? CR_KEEP_F | CR_KEEP_HF | CR_KEEP_DF : any(4) == 0 ? any(4) << CR_ROUND : 0;
    memcpy(t.arf + CONTROL, &t.cr0, 4);
    for (u32 at = 0; at < ARF0 + ACC_HIGH; at += 4) {
      if (at >= 40 * 64 && at < ARF0) continue;
      const u32 v = number(at >= ARF0 ? F : s.i.src[any(s.i.sources)].type);
      memcpy(registers(&t) + at, &v, 4);
    }
    for (u32 f = 0; f < 4; f++) {
      const u32 v = any(4) == 0 ? ONES : bits32();
      memcpy(t.arf + FLAGS + 4 * f, &v, 4);
    }
    const u32 mask = (any(2) ? ONES : bits32()) & s.all;
    if (mask == 0) continue;
    if (eu_fast_any(&s, 128)) {
      fast++;
      of[s.i.op]++;
      compare(&s, &t, mask, "for any CPU");
    }
#ifdef __x86_64__
    if (__builtin_cpu_supports("x86-64-v3") && eu_fast_v3(&s, 128)) compare(&s, &t, mask, "for x86-64-v3");
#endif
  }
  check(fast > many / 40, "only %u of %u instructions were done sixteen lanes at once", fast, many);
  static const u8 WANTED[] = {OP_ADD, OP_MUL, OP_MAD, OP_MOV, OP_SEL, OP_CMP, OP_AND, OP_SHL, OP_SHR, OP_ASR, OP_FRC, OP_MATH, OP_BFE, OP_BFN, OP_CSEL, OP_LZD, OP_MACL, OP_MACH};
  for (u32 n = 0; n < COUNT(WANTED); n++) check(of[WANTED[n]] > 0, "%s was never done sixteen lanes at once", eu_opcode_name(WANTED[n]));
}

/** The functions of the math unit against the C library's, which are right to the last place but for a few numbers in a billion. */
static void functions(void) {
  static const u32 AT[] = {0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x00800000, 0x7f7fffff, 0x4b000001, 0x3f000000};
  for (u32 n = 0; n < 20000; n++) {
    float x;
    const u32 bits = n < COUNT(AT) ? AT[n] : n % 4 == 0 ? bits32() : (0x36000000 + any(0x10000000)) | any(2) << 31;
    memcpy(&x, &bits, 4);
    // (Smaller ones are 0 to it.)
    if (fabsf(x) < 0x1p-126f && x != 0) continue;
    const double d = x;
    const double right[8] = {0, 1 / d, log2(fabs(d)), exp2(d), sqrt(d), 1 / sqrt(d), sin(d), cos(d)};
    for (u32 f = M_INV; f <= M_COS; f++) {
      const float good = (float)right[f], r = eu_math((enum math)f, x, 0);
      const bool same = r == good || (isnan(r) && isnan(good));
      // (Results that small are nobody's business.)
      check(same || fabsf(good) < 0x1p-126f || (f != M_INV && f != M_SQRT && fabsf(r - good) <= 0x1p-23f * fabsf(good)),
            "math function %u of %a is %a, not %a", f, (double)x, (double)r, (double)good);
    }
  }
  check(eu_math(M_POW, 3, 4) == 81 && eu_math(M_POW, 0, 2) == 0 && eu_math(M_POW, 5, 0) == 1, "powers are wrong");
}

// ------------------------------------------------------------ whole shaders

/** What eu_code.txt says of one; the text itself says how it's written. */
struct shader {
  char name[80];
  u32 lanes, grfs;
  bool urb;
  u32 code[1024], code_n;
  struct {
    enum { GIVE, PUT, WANT, FINDS } what;
    /** Of registers: bytes among all of them. */
    u64 at;
    u32 words[256], n;
    /** Not these. */
    bool whatever[256];
  } data[40];
  u32 data_n;
  char says[4][100];
  u32 says_n;
  enum ran ends;
};
enum { CODE = 0x100000, MEMORY = 0x200000, MEMORY_BYTES = 0x10000, SURFACES = 0x300000, SCRATCH = 0x400000 };
static u8 *code_there, *memory_there, *surfaces_there, *scratch_there;

/** A buffer, or a scratch space (6), as RENDER_SURFACE_STATE has it. */
static void surface(u32 n, u32 type, u64 at, u32 bytes) {
  const u32 last_one = bytes - 1;
  u32 w[16] = {type << 29};
  if (type == 4) {
    w[2] = (last_one & 127) | (last_one >> 7 & 0x3fff) << 16;
    w[3] = last_one >> 21 << 21;
  } else w[3] = last_one;
  w[8] = (u32)at;
  memcpy(surfaces_there + n * 64, w, 64);
  // (The binding table is behind them.)
  ((u32 *)(surfaces_there + 0x800))[n] = n * 64;
}
static u32 place(const char *name) {
  const u32 n = (u32)strtoul(name + (strncmp(name, "acc", 3) == 0 ? 3 : 1), NULL, 10);
  return name[0] == 'r' ? n * 64 : ARF0 + (name[0] == 'f' ? FLAGS + n * 4 : strncmp(name, "acc", 3) == 0 ? ACC + n * 64 : ADDRESS + n * 4);
}
static struct {
  char where[32];
  u32 lanes;
} asked;
/** A unit that isn't memory: it gives back what it was sent, the first registers of it. */
static bool echo(struct card *c, struct thread *t, const struct message *m) {
  snprintf(asked.where, sizeof asked.where, "%x %x %x", m->sfid, m->descriptor, m->extended);
  asked.lanes = m->lanes;
  u32 to = 0;
  for (u32 k = 0; k < 2; k++)
    for (u32 n = 0; n < m->from_grfs[k] && to < m->to_grfs; n++) memcpy(m->to + 64 * to++, m->from[k] + 64 * n, 64);
  return true;
}
/** Says how fast it runs, instead of whether it's right: that many rounds. */
static u32 rounds;
static void run_one(struct card *c, const struct shader *s, u64 most, bool closely) {
  static struct thread t;
  static const struct job job = {.who = "rcs0", .space = {.root = 1}};
  static u8 slm[4096];
  char what[120];
  snprintf(what, sizeof what, "%s (%s%s)", s->name, most == 1 ? "an instruction at a time" : "at once", closely ? "" : ", not looked at");
  memset(memory_there, 0, MEMORY_BYTES);
  memset(surfaces_there, 0, PAGE);
  memset(scratch_there, 0, MEMORY_BYTES);
  memset(slm, 0, sizeof slm);
  memset(code_there, 0, 2 * PAGE);
  memcpy(code_there, s->code, s->code_n * 4);
  // (Each time it's other code, so that all that's said when it's first read is said again.)
  static u32 runs;
  runs++;
  memcpy(code_there + PAGE - 4, &runs, 4);
  eu_look(c);
  eu_invalidate(c);
  c->o.shaders = closely ? SHADERS_ALL : SHADERS_NONE;
  memset(&t, 0, sizeof t);
  // (What one before it left behind.)
  memset(t.grf, 0x5a, sizeof t.grf);
  eu_begin(&t);
  t.job = &job;
  t.kind = "shader";
  t.instructions = CODE;
  t.instruction_base = CODE - 0x1000;
  t.grfs = s->grfs;
  t.lanes = s->lanes;
  t.surfaces = t.bindless = SURFACES;
  t.binding_table = SURFACES + 0x800;
  t.slm = slm;
  t.slm_bytes = sizeof slm;
  t.number = 3;
  t.sampler = t.pixel = t.typed = t.urb = echo;
  if (s->urb) t.urb_bytes = memory_there + 0x8000, t.urb_size = 0x1000;
  surface(1, 6, SCRATCH, 1024);
  for (u32 n = 0; n < s->data_n; n++) {
    const u32 bytes = s->data[n].n * 4;
    if (s->data[n].what == GIVE) eu_give(&t, 0, (u32)s->data[n].at, s->data[n].words, bytes);
    if (s->data[n].what == PUT && s->data[n].at < MEMORY) memcpy(code_there + s->data[n].at - CODE, s->data[n].words, bytes);
    else if (s->data[n].what == PUT && s->data[n].at >= SURFACES) surface(s->data[n].words[0], 4, s->data[n].words[1], s->data[n].words[2]);
    else if (s->data[n].what == PUT) memcpy(memory_there + s->data[n].at - MEMORY, s->data[n].words, bytes);
  }
  if (rounds != 0) {
    memcpy(t.grf[10], &rounds, 4);
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    while (eu_run(c, &t, 4096) == RUNS) {}
    clock_gettime(CLOCK_MONOTONIC, &to);
    const double seconds = (double)(to.tv_sec - from.tv_sec) + (double)(to.tv_nsec - from.tv_nsec) * 1e-9;
    printf("%s: %.1f million instructions a second\n", what, (double)t.ran / seconds * 1e-6);
    return;
  }
  matched = 0;
  memcpy(expected, s->says, sizeof expected);
  expected_n = s->says_n;
  listening = closely;
  enum ran ran = RUNS;
  while (ran == RUNS && t.ran < 20000) ran = eu_run(c, &t, most);
  listening = false;
  static const char *const HOW[] = {"ended", "runs for ever", "waits", "is stuck"};
  check(ran == s->ends, "%s: it %s, at byte 0x%x: %s", what, HOW[ran], t.ip, last);
  if (closely)
    for (u32 n = 0; n < s->says_n; n++) check(matched >> n & 1, "%s: nobody says \"%s\"", what, s->says[n]);
  for (u32 n = 0; n < s->data_n; n++) {
    if (s->data[n].what != WANT && s->data[n].what != FINDS) continue;
    const u8 *const at = s->data[n].what == WANT ? registers(&t) + s->data[n].at : memory_there + s->data[n].at - MEMORY;
    for (u32 k = 0; k < s->data[n].n; k++) {
      u32 v;
      memcpy(&v, at + k * 4, 4);
      if (s->data[n].whatever[k] || v == s->data[n].words[k]) continue;
      check(false, "%s: %s 0x%llx, word %u is %x, not %x", what, s->data[n].what == WANT ? "registers, byte" : "memory",
            (unsigned long long)s->data[n].at, k, v, s->data[n].words[k]);
      break;
    }
  }
  check(true, " ");
}
/** All the code there is. */
static u32 all_code[16384], all_code_n;
static void run_shader(struct card *c, const struct shader *s) {
  if (s->name[0] == 0) return;
  if (s->code_n == 0) bug("%s has no code: eu_code.py makes it", s->name);
  if (all_code_n + s->code_n <= COUNT(all_code)) memcpy(all_code + all_code_n, s->code, s->code_n * 4), all_code_n += s->code_n & ~3u;
  if (rounds == 0) run_one(c, s, 10000, true);
  if (rounds == 0) run_one(c, s, 1, true);
  run_one(c, s, 10000, false);
}
/** Code with bits of it turned around: whatever comes of that, it has to end, or go on, and nothing else be harmed. */
static void wild(struct card *c, u32 many) {
  static struct thread t;
  static const struct job job = {.who = "rcs0", .space = {.root = 1}};
  static u8 slm[4096];
  u32 ran[4] = {0};
  for (u32 n = 0; n < many; n++) {
    u32 *const code = (u32 *)code_there;
    for (u32 k = 0; k < 40; k += 4) {
      memcpy(code + k, all_code + any(all_code_n / 4) * 4, 16);
      for (u32 b = any(4); b > 0; b--) code[k + any(4)] ^= BIT(any(32));
      // (A last message now and then is enough.)
      if ((code[k] & 127) == OP_SEND && any(4) != 0) code[k + 1] &= ~4u;
    }
    eu_look(c);
    eu_invalidate(c);
    c->o.shaders = any(4) == 0 ? SHADERS_NONE : SHADERS_ALL;
    eu_begin(&t);
    t = (struct thread){.job = &job, .kind = "shader", .instructions = CODE, .grfs = any(2) ? 128 : 256, .lanes = any(2) ? ONES : bits32(),
                        .surfaces = SURFACES, .bindless = SURFACES, .binding_table = SURFACES + 0x800, .slm = slm, .slm_bytes = sizeof slm,
                        .number = 3, .sampler = echo, .pixel = echo, .typed = echo, .urb = echo, .gateway = echo};
    for (u32 k = 0; k < 128 * 16; k++) ((u32 *)t.grf)[k] = any(4) != 0 ? MEMORY + any(0x4000) * 4 : bits32();
    for (u32 k = 0; k < 8; k++) ((u32 *)(t.arf + ADDRESS))[k] = any(0x2000) | any(0x2000) << 16;
    enum ran r = RUNS;
    for (u32 turns = 0; turns < 3 && r == RUNS; turns++) r = eu_run(c, &t, 100);
    ran[r]++;
    if (any(64) == 0) memset(memory_there, 0, MEMORY_BYTES), memset(surfaces_there, 0, PAGE);
  }
  check(ran[STUCK] > 0 && ran[ENDED] > 0, "of %u shaders with something wrong %u came to an end, and %u were stuck", many, ran[ENDED], ran[STUCK]);
}
static void shaders(struct card *c, const char *only) {
  static struct shader s;
  code_there = region(CODE, 2 * PAGE);
  memory_there = region(MEMORY, MEMORY_BYTES);
  surfaces_there = region(SURFACES, PAGE);
  scratch_there = region(SCRATCH, MEMORY_BYTES);
  FILE *const f = fopen("tests/eu_code.txt", "r");
  if (f == NULL) bug("tests/eu_code.txt isn't there: tests run where the Makefile is");
  char line[4096];
  while (fgets(line, sizeof line, f) != NULL) {
    line[strcspn(line, "\n")] = 0;
    char *more = line, *const word = strsep(&more, " ");
    if (strcmp(word, "==") == 0) {
      if (only == NULL || strstr(s.name, only) != NULL) run_shader(c, &s);
      s = (struct shader){.lanes = 0xff, .grfs = 128, .ends = ENDED};
      snprintf(s.name, sizeof s.name, "%s", more);
    } else if (strcmp(word, ".urb") == 0) s.urb = true;
    else if (strcmp(word, ".lanes") == 0) s.lanes = (u32)strtoul(more, NULL, 16);
    else if (strcmp(word, ".grfs") == 0) s.grfs = (u32)atol(more);
    else if (strcmp(word, ".ends") == 0) s.ends = strcmp(more, "stuck") == 0 ? STUCK : strcmp(more, "waits") == 0 ? WAITS : ENDED;
    else if (strcmp(word, ".says") == 0) snprintf(s.says[s.says_n++], sizeof s.says[0], "%s", more);
    else if (strcmp(word, ".code") == 0)
      while (more != NULL) s.code[s.code_n++] = (u32)strtoul(strsep(&more, " "), NULL, 16);
    else if (strcmp(word, ".poke") == 0) {
      const char *const at = strsep(&more, " ");
      // (It's before the code.)
      s.data[s.data_n].what = PUT;
      s.data[s.data_n].at = CODE + strtoul(at, NULL, 16);
      s.data[s.data_n].n = 1;
      s.data[s.data_n++].words[0] = (u32)strtoul(more, NULL, 16);
    } else if (word[0] == '.' && strcmp(word, ".iga") != 0) {
      const char *const at = strsep(&more, " ");
      const u32 n = s.data_n++;
      s.data[n].what = strcmp(word, ".give") == 0 ? GIVE : strcmp(word, ".want") == 0 ? WANT : strcmp(word, ".finds") == 0 ? FINDS : PUT;
      s.data[n].at = s.data[n].what == GIVE || s.data[n].what == WANT ? place(at) : strtoul(at, NULL, 16);
      if (strcmp(word, ".surface") == 0) {
        s.data[n].words[s.data[n].n++] = (u32)s.data[n].at;
        s.data[n].at = SURFACES;
      }
      while (more != NULL) {
        const char *const w = strsep(&more, " ");
        s.data[n].whatever[s.data[n].n] = w[0] == '-';
        s.data[n].words[s.data[n].n++] = (u32)strtoul(w, NULL, 16);
      }
    }
  }
  fclose(f);
  if (only == NULL || strstr(s.name, only) != NULL) run_shader(c, &s);
}

/** What a unit was asked, and how the CPU reckons with floats then. */
static struct {
  struct message m;
  u32 times, floats;
} met;
static bool note(struct card *c, struct thread *t, const struct message *m) {
  met.m = *m;
  met.times++;
  met.floats = eu_enter(CR_KEEP_F, false);
  eu_leave(met.floats);
  return m->descriptor % 5 != 0;
}
/** Messages to other units than memory: the unit is asked the same by eu_send() and by what's quicker, and floats are as they were afterwards. */
static void messages(struct card *c, u32 many) {
  static struct thread t;
  static const struct job job = {.who = "rcs0", .space = {.root = 1}};
  static const u8 WIDTHS[] = {1, 8, 16, 32};
  u32 quick = 0;
  for (u32 n = 0; n < many; n++) {
    struct step s = {0};
    struct inst *const i = &s.i;
    i->op = OP_SEND, i->form = FORM_SEND, i->bytes = 16, i->sources = 2;
    i->function = (u8)(any(20) == 0 ? any(16) : any(3) ? TO_SAMPLER : any(2) ? TO_RENDER : TO_INTERPOLATOR);
    if (i->function == TO_UGM || i->function == TO_SLM || i->function == TO_TGM || i->function == TO_URB) continue;
    i->lanes = WIDTHS[any(4)];
    i->first = (u8)(any(3) ? 0 : any(32 / i->lanes) * i->lanes);
    i->ends = any(4) == 0;
    i->bindless = any(2);
    i->extra = any(2) ? bits32() : 0;
    i->descriptor = (bits32() & 0xfffff) | (any(3) ? any(9) : any(32)) << 20 | any(any(3) ? 9 : 16) << 25;
    i->second_length = (u8)(any(2) ? 0 : any(16));
    i->extended = bits32() & ~(31u << 6);
    i->src[0].file = any(50) ? GRF : ARF, i->src[0].nr = (u8)any(256);
    i->src[1].file = i->second_length != 0 && any(50) ? GRF : ARF, i->src[1].nr = (u8)any(any(3) ? 100 : 256);
    i->dst.file = any(5) ? GRF : ARF, i->dst.nr = (u8)any(any(3) ? 100 : 256);
    i->descriptor_in_a0 = any(30) == 0, i->extended_in_a0 = any(30) == 0, i->extended_from = (u8)(any(8) * 4);
    for (u32 k = 0; k < 8; k++) ((u32 *)(void *)(t.arf + ADDRESS))[k] = bits32();
    t.job = &job, t.kind = "shader", t.grfs = any(2) ? 128 : 256;
    t.sampler = any(20) ? note : NULL, t.pixel = any(20) ? note : NULL, t.gateway = t.rays = note;
    const u32 mask = any(4) ? i->lanes == 32 ? ONES : BIT(i->lanes) - 1 : bits32() & (i->lanes == 32 ? ONES : BIT(i->lanes) - 1);

    s.send = eu_send;
    eu_unit_ready(&s, t.grfs);
    if (s.send == eu_send) continue;
    quick++;
    const u32 cr0 = any(3) ? 0 : any(4) << CR_ROUND | (any(2) ? CR_KEEP_F : 0), was = eu_enter(cr0, false);
    memset(&met, 0, sizeof met);
    const bool good = eu_send(c, &t, &s, mask);
    const struct message slow = met.m;
    const u32 times = met.times, floats = met.floats;
    memset(&met, 0, sizeof met);
    const bool now = s.send(c, &t, &s, mask);
    const u32 after = eu_enter(cr0, false), right = eu_enter(cr0, false);
    eu_leave(was);
    const struct message *const m = &met.m;
    check(now == good && met.times == times && (met.floats & ~63u) == (floats & ~63u) && (after & ~63u) == (right & ~63u) && m->sfid == slow.sfid &&
              m->descriptor == slow.descriptor && m->extended == slow.extended && m->bindless == slow.bindless && m->extra == slow.extra &&
              m->width == slow.width && m->first == slow.first && m->lanes == slow.lanes && m->ends == slow.ends && m->from[0] == slow.from[0] &&
              m->from[1] == slow.from[1] && m->from_grfs[0] == slow.from_grfs[0] && m->from_grfs[1] == slow.from_grfs[1] && m->to == slow.to &&
              m->to_grfs == slow.to_grfs,
          "a message to unit %u, descriptor %08x, is told otherwise the quick way", i->function, i->descriptor);
  }
  check(quick >= many / 3, "only %u of %u messages to units went the quick way", quick, many);
}
int main(int n, char **args) {
  static struct card card;
  eu_new(&card);
  if (getenv("EU_SEED") != NULL) seed = (u64)atol(getenv("EU_SEED")) + 1;
  if (n > 1 && strcmp(args[1], "speed") == 0) {
    rounds = 1000000;
    shaders(&card, "to time");
    return 0;
  }
  if (n > 2) shaders(&card, args[2]);
  else {
    const u32 many = n > 1 ? (u32)atol(args[1]) : 60000;
    shaders(&card, NULL);
    functions();
    both_ways(many);
    messages(&card, many);
    wild(&card, many / 10);
  }
  printf("eu: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
