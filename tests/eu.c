// The execution unit: arithmetic of sixteen lanes at once against that of one
// lane after the other, on instructions made at random; and shaders of a few
// instructions each (eu_code.txt), with what has to come of them.
//
//   eu            all of it
//   eu speed      how many instructions a second
#include "../src/eu.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
static char last[400];
static int said[4];
/** (The card's own say() would need the card.) */
void say(struct card *c, enum kind kind, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vsnprintf(last, sizeof last, fmt, args);
  va_end(args);
  said[kind]++;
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

static void check(bool good, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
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
                           OP_ADD3, OP_MAC,  OP_AVG,  OP_ROL, OP_ROR};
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
  const u32 common = TYPES[any(COUNT(TYPES))];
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
      if (any(6) == 0) o->file = ARF, o->nr = A_NULL << 4, o->sub = 0;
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
  static const u8 WANTED[] = {OP_ADD, OP_MUL, OP_MAD, OP_MOV, OP_SEL, OP_CMP, OP_AND, OP_SHL, OP_SHR, OP_ASR, OP_FRC, OP_MATH, OP_BFE, OP_BFN, OP_CSEL, OP_LZD};
  for (u32 n = 0; n < COUNT(WANTED); n++) check(of[WANTED[n]] > 0, "%s was never done sixteen lanes at once", eu_opcode_name(WANTED[n]));
  (void)region;
}

int main(int n, char **args) {
  static struct card card;
  eu_new(&card);
  both_ways(n > 1 ? (u32)atol(args[1]) : 200000);
  printf("eu: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
