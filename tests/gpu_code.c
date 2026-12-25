// An execution unit's code as SPIR-V (src/gpu_code*.c) against eu.c: programs
// made at random, each run by some dozens of threads at once, whose registers
// have to be the same then.
//
//   gpu_code                 all of it, on llvmpipe (which has to be there)
//   gpu_code -d NAME         on the device that has this in its name
//   gpu_code -n N -k K       so many programs of each kind, of so many instructions; EU_SEED=N: others
//   gpu_code KIND            only instructions, functions, programs, wild ones or memory
//   gpu_code -l -o N KIND    only the Nth of those programs, and what it is if it's wrong; with -m: made as small as can be
//   gpu_code -w DIRECTORY    writes each module there, and does no more with it
//   gpu_code -v              has spirv-val look at each
#include "../src/gpu_code.h"
#include "../src/gpu_device.h"
#include "../src/eu_float.h"
#include "eu_encode.h"
#include <math.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures, checks;
static bool loud;
void say(struct card *c, enum kind kind, const char *fmt, ...) {}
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
  if (good || failures++ > 30) return;
  va_list args;
  va_start(args, fmt);
  printf("gpu_code: ");
  vprintf(fmt, args);
  putchar('\n');
  va_end(args);
}

// ----------------------------------------------------------------- memory

struct region {
  u64 at, size;
  u8 *bytes;
};
static struct region regions[16];
static u32 regions_n;
/** Memory that programs have to do with, twice: 0: what eu.c alone does with it; 1: the device's, and what the CPU does for it. */
static u32 side;
static u8 *memory_at(u64 va, bool write);
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  if (va >= 1ull << 40) {
    *left = PAGE - va % PAGE;
    return memory_at(va, write);
  }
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

// ------------------------------------------------------------------ chance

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

// ------------------------------------------------------- memory of programs

/**
 * Regions of 2 MiB from GUEST on: one of pages, which lie anywhere, some of them missing, some only there to be read on the device, and
 * which each thread has two of for itself; one in one piece; and one with a page of surfaces' states, and data that's only read.
 */
#define GUEST 0x7f1200200000ull
enum { REGION = 2 << 20, WINDOW = 2 * PAGE, STATES = 2 * REGION, DATA = STATES + PAGE, DATA_BYTES = 4 * PAGE, MEMORY_BYTES = 3 * REGION };
static struct gpu_buffer shared;
static u8 *plain;
/** Of each page of the first and the third region: where it is in `shared`; ONES: nowhere. Whether it can't be written there. */
static u32 page_is[1024];
static bool only_read[1024];
static u8 *memory_at(u64 va, bool write) {
  if (va < GUEST || va >= GUEST + MEMORY_BYTES) return NULL;
  const u32 at = (u32)(va - GUEST), page = at / PAGE, n = page >= 1024 ? page - 512 : page;
  if (page < 512 || page >= 1024) {
    if (page_is[n] == ONES) return NULL;
    return side == 0 ? plain + at : (u8 *)shared.map + page_is[n] * PAGE + at % PAGE;
  }
  return side == 0 ? plain + at : (u8 *)shared.map + at;
}

// ------------------------------------------------------------------ a device

enum { CODE = 0x100000, THREADS = 64 };
static struct gpu_device *device;
static struct gpu_buffer near, back;
/** Where things are in the two buffers. */
enum { STARTS = 0, TABLE = 0x4000, PAGES = 0x8000, MARKED = 0xc000, GIVEN = 0x10000, HOWS = 0, LEFTS = 0x1000, REGISTERS_AT = 0x10000, SLM = 0x300000 };
static const char *write_to;
static bool validate;
/** GC_LANES or GC_THREADS: only that form of it. */
static u32 form;
/** Instructions of a program that's made. */
static u32 length = 100;
static double compiling;
static u64 gpu_time, words_made;
/** Modules whose invocations are lanes. */
static u32 by_lanes;

struct shader {
  u32 code[4096], n;
  u32 grfs, lanes, cr0, slm;
  /** It has to do with memory; it has messages to the sampler, and goes on behind them. */
  bool memory, links;
  /** How many instructions it's long, for what's said. */
  u32 steps;
  struct inst list[1024];
};
static struct thread before[THREADS], cpu[THREADS];
static struct gpu_made made;
/** A thread's register, of those that came back; NULL: it didn't. */
static u8 *came_back(u32 thread, u32 grf) {
  u32 each = 0, at = 0;
  for (u32 r = 0; r < GRFS; r++) {
    const bool kept = made.kept[r / 64] >> (r % 64) & 1;
    if (r < grf) at += kept;
    each += kept;
  }
  if (!(made.kept[grf / 64] >> (grf % 64) & 1)) return NULL;
  return (u8 *)back.map + REGISTERS_AT + (thread * each + at) * 64;
}

/** Memory as gpu.h has the device find it. */
static void make_table(void) {
  struct gpu_region *const table = (void *)((u8 *)near.map + TABLE);
  u64 *const pages = (void *)((u8 *)near.map + PAGES);
  memset(table, 0, 8 * sizeof *table);
  for (u32 n = 0; n < 1024; n++) pages[n] = page_is[n] == ONES ? 0 : (shared.at + page_is[n] * (u64)PAGE) | GPU_THERE | (only_read[n] ? 0 : GPU_WRITES);
  for (u32 r = 0; r < 3; r++) {
    const u32 region = (u32)(GUEST >> 21) + r + 1;
    u32 at = region * 0x9e3779b1u >> 12;
    while (table[at & 7].region != 0) at++;
    table[at & 7] = (struct gpu_region){.region = region, .marks = near.at + MARKED};
    if (r == 1) table[at & 7].to = (shared.at + REGION) | GPU_THERE | GPU_WRITES;
    else table[at & 7].pages = near.at + PAGES + (r == 2 ? 512 * 8 : 0);
  }
}

static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
/** Has a shader's threads run there; those that stopped before begin_at, if that isn't 0. false: it can't be (which made.why says), or was told. */
static bool run_there(const struct shader *x, const char *name, bool all, u32 begin_at) {
  const struct gpu_ask ask = {.code = (const u8 *)x->code, .bytes = x->n * 4, .grfs = x->grfs, .lanes = x->lanes, .cr0 = x->cr0, .slm = x->slm, .group = x->slm != 0,
                              .given = {{GPU_THREAD, 0, 128}}, .from = begin_at, .can = gpu_device_can(device)};
  u64 kept[4];
  memcpy(kept, made.kept, sizeof kept);
  if (!gc_make(&ask, &made, (all ? GC_KEEP_ALL : 0) | form)) return false;
  check(begin_at == 0 || memcmp(kept, made.kept, sizeof kept) == 0, "%s: from byte %x on other registers come back than from the start", name, begin_at);
  words_made += made.count;
  by_lanes += made.of_thread != 1;
  if (write_to != NULL || validate) {
    char path[300], command[700];
    snprintf(path, sizeof path, "%s/%s.spv", write_to != NULL ? write_to : "tmp", name);
    FILE *const f = fopen(path, "wb");
    if (f == NULL) bug("%s can't be written", path);
    fwrite(made.words, 4, made.count, f);
    fclose(f);
    if (validate) {
      snprintf(command, sizeof command, "spirv-val --target-env vulkan1.3 --scalar-block-layout %s", path);
      check(system(command) == 0, "%s: spirv-val doesn't take it", name);
    }
  }
  const double from = seconds();
  struct gpu_pipeline *const p = gpu_pipeline_new(device, made.words, made.count, made.subgroup, NULL, 0);
  compiling += seconds() - from;
  if (loud) fprintf(stderr, "%s: %u words, compiled in %.2f s\n", name, made.count, seconds() - from);
  free(made.words);
  check(p != NULL, "%s: the device doesn't take the module", name);
  if (p == NULL) return false;
  struct gpu_start *const starts = (void *)((u8 *)near.map + STARTS);
  for (u32 t = 0; t < THREADS && begin_at == 0; t++) {
    starts[t] = (struct gpu_start){.lanes = before[t].lanes, .number = t};
    memcpy((u8 *)near.map + GIVEN + t * 128 * 64, before[t].grf, 128 * 64);
  }
  if (begin_at == 0) memset(back.map, 0, REGISTERS_AT);
  if (x->memory && begin_at == 0) make_table();
  const struct gpu_push push = {.table = near.at + TABLE, .regions = 7, .surfaces = GUEST + STATES, .bindless = GUEST + STATES + 0x400,
                                .binding_table = GUEST + STATES + 0x800, .general = GUEST, .instructions = CODE, .threads = THREADS, .budget = 1000, .starts = near.at + STARTS, .given = {near.at + GIVEN}, .hows = back.at + HOWS,
                                .lefts = back.at + LEFTS, .registers = back.at + REGISTERS_AT, .slm = back.at + SLM};
  u64 ns = 0;
  bool good = gpu_begin(device);
  if (good) gpu_dispatch(device, p, &push, sizeof push, (THREADS * made.of_thread + made.invocations - 1) / made.invocations);
  const u64 number = good ? gpu_submit(device) : 0;
  good = number != 0 && gpu_wait(device, number, &ns);
  gpu_time += ns;
  check(good, "%s: the device didn't do it: %s", name, gpu_device_lost(device));
  gpu_pipeline_free(device, p);
  return good;
}
static const struct job job = {.who = "test", .space = {.root = 1}};
static void bring_code(struct card *c, const struct shader *x) {
  static u32 runs;
  u8 *const code = regions[0].bytes;
  memset(code, 0, regions[0].size);
  memcpy(code, x->code, x->n * 4);
  runs++;
  memcpy(code + regions[0].size - 4, &runs, 4);
  eu_look(c);
  eu_invalidate(c);
  c->o.shaders = SHADERS_NONE;
}
/** The same by eu.c: so many instructions of it. */
static void run_here(struct card *c, const struct shader *x, u64 most) {
  bring_code(c, x);
  for (u32 t = 0; t < THREADS; t++) {
    struct thread *const p = &cpu[t];
    *p = before[t];
    eu_begin(p);
    p->job = &job;
    p->kind = "shader";
    p->instructions = CODE;
    p->instruction_base = CODE;
    p->grfs = x->grfs;
    p->cr0 = x->cr0;
    p->number = t;
    while (p->ran < most && eu_run(c, p, most - p->ran) == RUNS) {}
  }
}

/** The same, or none both. */
static bool same_numbers(u32 type, u32 a, u32 b) {
  if (a == b) return true;
  // (One that's none is as good as another.)
  if (type == F) return (a & 0x7fffffff) > 0x7f800000 && (b & 0x7fffffff) > 0x7f800000;
  if (type != HF && type != BF) return false;
  const u32 none = type == HF ? 0x7c00 : 0x7f80;
  for (u32 h = 0; h < 32; h += 16) {
    const u32 p = a >> h & 0xffff, q = b >> h & 0xffff;
    if (p != q && !((p & 0x7fff) > none && (q & 0x7fff) > none)) return false;
  }
  return true;
}
/** How far apart two floats are, in units in the last place. */
static u32 apart(u32 a, u32 b) {
  const i64 x = a >> 31 ? -(i64)(a & 0x7fffffff) : (i64)a, y = b >> 31 ? -(i64)(b & 0x7fffffff) : (i64)b;
  const i64 d = x > y ? x - y : y - x;
  return d > ONES ? ONES : (u32)d;
}

// -------------------------------------------------- an instruction at a time

/** Lanes of the threads that are tried: what the device's subgroups can be, so that an invocation can be a lane, if that's asked for. */
static u32 width = 32, only_width;
static void choose_width(u32 n) {
  const struct gpu_can *const can = gpu_device_can(device);
  if (only_width != 0) width = only_width;
  else if (form == GC_THREADS || can->subgroup_most >= 32) width = n % 2 == 0 ? 16 : 32;
  else width = can->subgroup_most >= 16 ? 16 : 8;
}
/** One made at random, that the hardware would take: it reads r8 to r24, and writes to `to` and the one after it, or an accumulator. */
static bool make(struct inst *i, u32 to, bool functions) {
  static const u8 OPS[] = {OP_ADD,  OP_ADD,  OP_MUL,  OP_MUL, OP_MAD,  OP_MAD,  OP_MOV,  OP_MOV, OP_MOV,  OP_MOV,  OP_SEL,  OP_SEL,
                           OP_CMP,  OP_CMP,  OP_AND,  OP_OR,  OP_XOR,  OP_NOT,  OP_SHL,  OP_SHR, OP_ASR,  OP_FRC,  OP_RNDD, OP_RNDU,
                           OP_RNDZ, OP_RNDE, OP_BFE,  OP_BFI1, OP_BFI2, OP_BFN,  OP_LZD, OP_FBL,  OP_FBH, OP_CBIT, OP_CSEL, OP_BFREV,
                           OP_ADD3, OP_MAC,  OP_AVG,  OP_ROL, OP_ROR,  OP_CMPN, OP_ADDC, OP_SUBB, OP_MACH, OP_MACL, OP_DP4A, OP_SRND};
  static const u8 TYPES[] = {F, F, F, F, F, F, UD, UD, UD, D, D, D, UW, W, HF, HF, UB, B, UQ, Q, BF, DF};
  static const u8 FUNCTIONS[] = {M_INV, M_LOG, M_EXP, M_SQRT, M_RSQ, M_SIN, M_COS};
  *i = (struct inst){.op = functions ? OP_MATH : OPS[any(COUNT(OPS))], .bytes = 16};
  u32 sources;
  i->form = (u8)eu_form(i->op, &sources);
  i->sources = (u8)sources;
  i->lanes = (u8)(any(3) == 0 ? 1u << any(6) : any(4) == 0 ? 1 : any(3) == 0 ? 32 : width < 16 ? width : 16);
  if (i->lanes <= width / 2 && any(8) == 0) i->first = (u8)(width / 2);
  i->no_mask = any(3) == 0;
  i->saturate = any(6) == 0;
  if (i->op == OP_CMP || i->op == OP_CMPN || i->op == OP_CSEL || any(6) == 0) i->cond = (u8)(1 + any(6));
  if (i->cond != C_NONE && any(12) == 0) i->cond = any(2) ? C_U : C_O;
  if (i->op == OP_SEL) {
    if (any(2)) i->cond = C_NONE, i->predicate = P_NORMAL;
    else i->cond = (u8)(1 + any(6));
  } else if (any(4) == 0) i->predicate = (u8)(1 + any(3));
  i->inverse = any(2);
  i->flag = (u8)(i->lanes == 32 || i->first ? any(4) * 2 : any(8));
  if (i->op == OP_MATH) i->function = FUNCTIONS[any(COUNT(FUNCTIONS))];
  if (i->op == OP_BFN) i->function = (u8)any(256);
  const u32 common = i->op == OP_MATH && any(4) ? F : TYPES[any(COUNT(TYPES))];
  struct operand *all[4] = {&i->dst, &i->src[0], &i->src[1], &i->src[2]};
  for (u32 k = 0; k <= sources; k++) {
    struct operand *o = all[k];
    o->type = (u8)(any(4) || i->op == OP_MATH ? common : TYPES[any(COUNT(TYPES))]);
    if (i->op == OP_SRND) o->type = k == 0 ? HF : F;
    // (Nobody knows what most do with the other kind.)
    if ((i->op >= OP_NOT && i->op <= OP_XOR) || (i->op >= OP_SHR && i->op <= OP_SHL) || (i->op >= OP_BFN && i->op <= OP_ROL) || i->op >= OP_BFREV ||
        (i->op >= OP_MACH && i->op <= OP_MACL && i->op != OP_SRND))
      while (type_float(o->type)) o->type = TYPES[any(COUNT(TYPES))];
    if (i->op >= OP_FRC && i->op <= OP_RNDZ)
      while (!type_float(o->type)) o->type = TYPES[any(COUNT(TYPES))];
    if (i->op == OP_BFI2) o->type = D;
    if (i->op == OP_DP4A) o->type = any(2) ? D : UD;
    if ((i->op == OP_MACH || i->op == OP_MACL || i->op == OP_ADDC || i->op == OP_SUBB) && any(4)) o->type = any(2) && i->op < OP_ADDC ? D : UD;
    const u32 size = type_size(o->type);
    o->file = GRF;
    o->nr = (u8)(8 + any(8) * 2);
    o->sub = (u8)(any(2) ? 0 : any(64) / size * size);
    if (k == 0) {
      o->nr = (u8)to;
      o->hstride = (u8)(any(3) ? 1 : 1u << any(3));
      if (any(8) == 0) o->file = ARF, o->nr = A_NULL << 4, o->sub = 0;
      else if (any(8) == 0) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(4) * 2);
      continue;
    }
    o->negate = any(6) == 0;
    o->abs = any(8) == 0;
    if (any(6) == 0 && k != 2) {
      o->file = IMM;
      o->negate = o->abs = false;
      if (any(4) == 0 && sources < 3) o->type = (u8)(type_float(o->type) ? VF : any(2) ? V : UV);
      o->imm = number(o->type);
      if (size == 2) o->imm = (o->imm & 0xffff) * 0x10001;
      if (size == 8 && sources == 1) o->imm |= (u64)number(F) << 32;
      continue;
    }
    // (Of an accumulator only integers can be told here: what's none is another there.)
    if (any(10) == 0 && !type_float(o->type)) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(4) * 2);
    const u32 how = any(4);
    if (how == 0 || i->lanes == 1) o->vstride = 0, o->width = 1, o->hstride = 0;
    else if (how == 1) {
      const u8 rows[][3] = {{8, 8, 1}, {1, 4, 0}, {4, 2, 2}, {2, 2, 1}, {16, 8, 2}, {4, 4, 1}, {0, 4, 1}, {8, 4, 2}};
      const u32 r = any(COUNT(rows));
      o->vstride = rows[r][0], o->width = rows[r][1], o->hstride = rows[r][2];
    } else o->vstride = (u8)(any(3) ? 1 : 1u << any(4)), o->width = 1, o->hstride = 0;
  }
  if (sources == 3 && i->dst.sub + (i->lanes - 1u) * i->dst.hstride * type_size(i->dst.type) >= 128) return false;
  // (Nobody mixes doubles with other floats when there are three sources: nothing's known of that.)
  for (u32 k = 1; k <= sources && sources == 3; k++)
    if ((all[k]->type == DF) != (i->dst.type == DF)) return false;
  // (The condition would go by what's cut off of it, too.)
  if (i->op == OP_FRC) i->cond = C_NONE;
  // (An accumulator of floats would have what's none in it.)
  if (i->dst.file == ARF && i->dst.nr >> 4 == A_ACC && type_float(i->dst.type)) return false;
  return eu_refuses(i, 256) == NULL;
}
/** As it's read again: with what three sources can't say left out. */
static bool add(struct shader *x, const struct inst *i) {
  struct inst read;
  eu_encode(i, x->code + x->n);
  if (eu_decode(x->code + x->n, &read) != NULL || eu_refuses(&read, x->grfs) != NULL || read.op != i->op || read.lanes != i->lanes ||
      read.dst.nr != i->dst.nr || read.dst.type != i->dst.type) {
    memset(x->code + x->n, 0, 16);
    return false;
  }
  x->list[x->steps++] = read;
  x->n += 4;
  return true;
}
static struct inst move(u32 type, u32 to_file, u32 to, u32 from, u32 lanes) {
  struct inst i = {.op = OP_MOV, .form = FORM_ONE, .bytes = 16, .sources = 1, .lanes = (u8)lanes, .no_mask = true};
  i.dst = (struct operand){.file = (u8)to_file, .nr = (u8)to, .type = (u8)type, .hstride = 1};
  i.src[0] = (struct operand){.file = GRF, .nr = (u8)from, .type = (u8)type, .vstride = 1, .width = 1};
  if (lanes == 1) i.src[0].vstride = 0;
  return i;
}
/** Flags and accumulators begin with something. */
static void begin(struct shader *x) {
  struct inst i = move(UD, ARF, A_FLAG << 4, 4, 1);
  for (u32 f = 0; f < 4; f++) {
    i.dst.nr = (u8)(A_FLAG << 4 | f);
    i.src[0].sub = (u8)(f * 4);
    add(x, &i);
  }
  for (u32 a = 0; a < 8; a++) {
    i = move(UD, ARF, A_ACC << 4 | a, 40 + a, 16);
    add(x, &i);
  }
}
/** And end as registers that can be compared. */
static void end(struct shader *x) {
  for (u32 f = 0; f < 4; f++) {
    struct inst i = move(UD, GRF, 5, A_FLAG << 4 | f, 1);
    i.src[0].file = ARF;
    i.dst.sub = (u8)(f * 4);
    add(x, &i);
  }
  for (u32 a = 0; a < 8; a++) {
    struct inst i = move(UD, GRF, 40 + a, A_ACC << 4 | a, 16);
    i.src[0].file = ARF;
    add(x, &i);
  }
}

static u32 done_of[128], refused_n;
static u32 furthest[16][THREADS];
static double log_off;
/** Sines and cosines, by how large the angle is, as devices go wrong with large ones: units in the last place (of results that aren't small), and by how much. */
static const float ANGLES[] = {3.1415927f, 128, 32768, 1e38f};
static struct {
  u32 units, n;
  double off;
} trig[2][COUNT(ANGLES)];
static void see_trig(const struct inst *i, u32 thread, u32 lane, u32 want, u32 got) {
  const i32 p = i->src[0].file == IMM || i->src[0].type != F || i->saturate ? -1 : eu_lane(&before[thread], i, &i->src[0], true, lane);
  if (p < 0) return;
  const float x = fabsf(*(const float *)(const void *)((const u8 *)before[thread].grf + p)), a = from_bits(want), b = from_bits(got);
  if (!(x <= ANGLES[COUNT(ANGLES) - 1])) return;
  u32 k = 0;
  while (x > ANGLES[k]) k++;
  const u32 f = i->function == M_COS;
  const double off = fabs((double)a - (double)b);
  trig[f][k].n++;
  // (One that's no number is as wrong as can be.)
  if (!(off <= trig[f][k].off)) trig[f][k].off = isnan(off) ? INFINITY : off;
  if (fabsf(a) > 0.1f && apart(want, got) > trig[f][k].units) trig[f][k].units = apart(want, got);
}
/** Which of them alone is done; and whether what's wrong with one is made smaller: whatever of it doesn't matter becomes nop. */
static u32 only_one = ONES;
static bool smaller;
static void list(const struct shader *x) {
  for (u32 k = 0; k < x->steps && loud; k++) {
    char text[200];
    eu_text(&x->list[k], text, sizeof text);
    printf("%4x %s\n", k * 16, text);
  }
}
/** All threads of one there and here, and what's different. */
static void single(struct card *c, const struct shader *x, const char *name, bool functions) {
  if (!run_there(x, name, true, 0)) {
    check(false, "%s can't be: %s", name, made.why);
    return;
  }
  run_here(c, x, x->steps);
  // Of what's wrong the first instruction is told: others may have gone by the flags it set.
  u32 wrong = 0, worst = ONES;
  static char told[400];
  for (u32 t = 0; t < THREADS; t++) {
    const u32 how = ((u32 *)((u8 *)back.map + HOWS))[t];
    const struct gpu_left *const left = &((struct gpu_left *)(void *)((u8 *)back.map + LEFTS))[t];
    if (how != GPU_STOPPED || left->ip != x->n * 4) {
      // It stopped at one that can't be had there: that's to be seen by itself.
      if (t == 0) refused_n++;
      check(how == GPU_STOPPED && left->why == GPU_BY_CODE, "%s: thread %u ended as %u, at byte %x, for %u", name, t, how, left->ip, left->why);
      if (how != GPU_STOPPED) break;
    }
    const u32 stopped = left->ip / 16;
    if (t == 0)
      for (u32 k = 0; k < stopped; k++) done_of[x->list[k].op]++;
    if (left->ip != x->n * 4) {
      char text[200];
      eu_text(&x->list[stopped], text, sizeof text);
      if (t == 0 && loud) printf("%s: it stops at %s\n", name, text);
      break;
    }
    const u8 *const want = cpu[t].grf[0], *got = NULL;
    for (u32 at = 0; at < 256 * 64; at += 4) {
      u32 a, b;
      if (at % 64 == 0) got = came_back(t, at / 64);
      if (got == NULL) continue;
      memcpy(&a, want + at, 4);
      memcpy(&b, got + at % 64, 4);
      if (a == b) continue;
      const u32 r = at / 64, k = r >= 48 ? 12 + (r - 48) / 2 : 0;
      const struct inst *const i = &x->list[k];
      if (r >= 48 && same_numbers(i->dst.type, a, b)) continue;
      // (The card itself cuts off what frc's result has too much; eu_slow.c rounds it. The device may be that card.)
      if (r >= 48 && i->op == OP_FRC && (i->dst.type == DF || (i->dst.type == F && a == b + 1))) continue;
      if (r >= 48 && i->dst.type == DF) {
        u64 p, q;
        memcpy(&p, want + (at & ~7u), 8);
        memcpy(&q, got + at % 64 / 8 * 8, 8);
        if ((p & ~(1ull << 63)) > 0x7ffull << 52 && (q & ~(1ull << 63)) > 0x7ffull << 52) continue;
      }
      if (functions && r >= 48 && i->dst.type == F && i->cond == C_NONE) {
        const u32 far = apart(a, b);
        if (i->function == M_SIN || i->function == M_COS) {
          see_trig(i, t, (at - (i->dst.nr * 64u + i->dst.sub)) / (i->dst.hstride * 4u), a, b);
          continue;
        }
        u32 *const f = &furthest[i->function][0];
        // (A logarithm near 0 is off by as little as others, which is many units there.)
        const double off = fabs((double)from_bits(a) - (double)from_bits(b));
        if (i->function == M_LOG && far > 8 && off < 1e-6) {
          if (off > log_off) log_off = off;
          continue;
        }
        check(far <= 8, "%s: thread %u: a math function's result is %u units in the last place off: %08x, not %08x", name, t, far, b, a);
        if (far > f[0]) f[0] = far, f[1] = a, f[2] = b;
        continue;
      }
      if (functions) continue;
      if (loud && wrong == 0) {
        printf("%s, thread %u, r%u, as it is and as it should be:\n", name, t, r);
        for (u32 q = 0; q < 16; q++) printf(" %08x", ((const u32 *)(const void *)got)[q]);
        putchar('\n');
        for (u32 q = 0; q < 16; q++) printf(" %08x", ((const u32 *)(const void *)(want + r * 64))[q]);
        putchar('\n');
      }
      wrong++;
      if (k >= worst) continue;
      worst = k;
      char text[200];
      eu_text(i, text, sizeof text);
      int used = snprintf(told, sizeof told, "thread %u, cr0 %x: r%u.%u (byte) has %08x, not %08x: %s", t, x->cr0, r, at % 64, b, a, r >= 48 ? text : "(flags or accumulators)");
      for (u32 q = 0; q < i->sources && r >= 48; q++) {
        const u32 lane = (at - (i->dst.nr * 64u + i->dst.sub)) / (i->dst.hstride * type_size(i->dst.type));
        const i32 p = i->src[q].file == IMM ? -1 : eu_lane(&before[t], i, &i->src[q], true, lane);
        if (p >= 0 && p < 128 * 64) used += snprintf(told + used, sizeof told - (size_t)used, "; source %u: %08x %08x", q, *(const u32 *)(const void *)((const u8 *)before[t].grf + (p & ~3)), *(const u32 *)(const void *)((const u8 *)before[t].grf + (p & ~3) + 4));
      }
    }
  }
  check(wrong == 0, "%s: %s", name, told);
}
/** What doesn't matter for its being wrong becomes nop. */
static void simplest(struct card *c, struct shader *x, const char *name) {
  const bool told = loud;
  loud = false;
  for (u32 k = 0; k < x->steps; k++) {
    const struct inst was = x->list[k];
    x->list[k] = (struct inst){.op = OP_NOP, .form = FORM_NOP, .bytes = 16, .lanes = 1};
    eu_encode(&x->list[k], x->code + 4 * k);
    const int before_it = failures;
    failures = 100;
    single(c, x, name, false);
    if (failures == 100) {
      x->list[k] = was;
      eu_encode(&was, x->code + 4 * k);
    }
    failures = before_it;
  }
  loud = told;
  list(x);
  single(c, x, name, false);
}
static void instructions(struct card *c, u32 many, bool functions) {
  static struct shader x;
  const struct gpu_can *const can = gpu_device_can(device);
  char name[80];
  for (u32 n = 0; n < many; n++) {
    memset(&x, 0, sizeof x);
    x.grfs = 256;
    // (Instructions of more lanes than the thread's are there too: they're the thread's, not a lane's, then.)
    choose_width(n);
    x.lanes = width;
    x.cr0 = any(3) == 0 && can->keeps32 ? CR_KEEP_F | CR_KEEP_DF | CR_KEEP_HF : any(2) ? CR_KEEP_HF : 0;
    if (any(8) == 0 && can->to_zero32) x.cr0 |= 3 << CR_ROUND;
    begin(&x);
    for (u32 to = 48; to < 254 && to < 48 + 2 * length; to += 2) {
      struct inst i;
      do {
        while (!make(&i, to, functions)) {}
      } while (!add(&x, &i));
    }
    end(&x);
    // Registers of all sorts.
    for (u32 t = 0; t < THREADS; t++) {
      memset(&before[t], 0, sizeof before[t]);
      before[t].lanes = (t % 4 == 0 ? ONES : t % 4 == 1 ? 0xffff : bits32() | 1) & (width == 32 ? ONES : BIT(width) - 1);
      for (u32 at = 0; at < 128 * 16; at++) ((u32 *)before[t].grf)[at] = number(x.list[any(x.steps)].src[0].type);
    }
    snprintf(name, sizeof name, "%s%u", functions ? "functions" : "instructions", n);
    if (only_one != ONES && only_one != n) continue;
    if (loud && only_one == n) list(&x);
    const int failed = failures;
    single(c, &x, name, functions);
    if (smaller && failures != failed) simplest(c, &x, name);
  }
}

// ------------------------------------------------------------ whole programs

/** While one's written: places that are named before they're known. */
enum { LABELS = 256 };
struct writer {
  struct shader *x;
  u32 at[LABELS], labels;
  struct {
    u32 step, jip, uip;
  } jumps[256];
  u32 jumps_n;
  /** The place the lanes that don't go on wait at next: of the innermost if or loop. Of the innermost loop: its end. */
  u32 inner, loop_end, end;
  u32 depth;
};
static u32 label(struct writer *w) { return w->labels++; }
static void here(struct writer *w, u32 l) { w->at[l] = w->x->n * 4; }
static struct inst with_lanes(u32 op, u32 lanes) {
  struct inst i = {.op = (u8)op, .bytes = 16, .lanes = (u8)lanes};
  u32 sources;
  i.form = (u8)eu_form(op, &sources);
  i.sources = (u8)sources;
  return i;
}
static struct operand grf(u32 type, u32 nr) { return (struct operand){.file = GRF, .type = (u8)type, .nr = (u8)nr, .vstride = 1, .width = 1, .hstride = 0}; }
static struct operand constant(u32 type, u32 v) { return (struct operand){.file = IMM, .type = (u8)type, .imm = v}; }
static struct operand to_grf(u32 type, u32 nr) { return (struct operand){.file = GRF, .type = (u8)type, .nr = (u8)nr, .hstride = 1}; }
static struct operand nowhere(u32 type) { return (struct operand){.file = ARF, .type = (u8)type, .nr = A_NULL << 4, .hstride = 1}; }
static void put(struct writer *w, struct inst i) {
  if (w->x->steps < COUNT(w->x->list) && w->x->n + 4 <= COUNT(w->x->code) && !add(w->x, &i)) {
    char text[200];
    eu_text(&i, text, sizeof text);
    bug("the test makes something the hardware doesn't do: %s: %s", text, eu_refuses(&i, w->x->grfs));
  }
}
static void jump(struct writer *w, u32 op, u32 flag, u32 jip, u32 uip) {
  struct inst i = with_lanes(op, op == OP_JMPI ? 1 : w->x->lanes);
  if (flag < 8) i.predicate = P_NORMAL, i.flag = (u8)flag, i.inverse = any(2);
  i.src[0].file = IMM;
  if (op == OP_JMPI) i.no_mask = true;
  if (op == OP_GOTO) i.branch_control = any(3) == 0;
  if (w->jumps_n == COUNT(w->jumps)) return;
  w->jumps[w->jumps_n].step = w->x->steps;
  w->jumps[w->jumps_n].jip = jip;
  w->jumps[w->jumps_n++].uip = uip;
  put(w, i);
}
static void patch(struct writer *w) {
  for (u32 k = 0; k < w->jumps_n; k++) {
    struct inst *const i = &w->x->list[w->jumps[k].step];
    const u32 at = w->jumps[k].step * 16;
    i->jip = (i32)(w->at[w->jumps[k].jip] - at);
    i->uip = (i32)(w->at[w->jumps[k].uip] - at);
    eu_encode(i, w->x->code + w->jumps[k].step * 4);
  }
}
/** Registers a program computes with: r8 to r15, that begin as they're given; loops count in r16 on. */
static u32 some_register(void) { return 8 + any(8); }
static void compare(struct writer *w, u32 flag) {
  struct inst i = with_lanes(OP_CMP, w->x->lanes);
  i.cond = (u8)(1 + any(6));
  i.flag = (u8)flag;
  i.dst = nowhere(D);
  i.src[0] = grf(D, some_register());
  i.src[1] = any(2) ? grf(D, some_register()) : constant(D, any(3) ? any(8) : bits32());
  put(w, i);
}
static u32 some_flag(const struct writer *w) { return w->x->lanes == 32 ? any(4) * 2 : any(8); }
static void compute(struct writer *w) {
  static const u8 OPS[] = {OP_ADD, OP_ADD, OP_ADD, OP_XOR, OP_AND, OP_OR, OP_MOV, OP_SEL, OP_SHL, OP_SHR, OP_MAD, OP_AVG, OP_ADDC, OP_CMP};
  struct inst i = with_lanes(OPS[any(COUNT(OPS))], any(4) == 0 ? 1 : any(5) == 0 ? 8 : w->x->lanes);
  if (i.lanes == 8 && any(2)) i.first = 8;
  i.no_mask = i.lanes == 1 || any(5) == 0;
  i.dst = to_grf(D, some_register());
  if (i.lanes == 1) i.dst.sub = (u8)(any(16) * 4);
  for (u32 k = 0; k < i.sources; k++) {
    i.src[k] = any(5) == 0 && k == 1 && i.sources == 2 ? constant(D, bits32()) : grf(D, some_register());
    if (i.lanes == 1 || any(6) == 0)
      if (i.src[k].file == GRF) i.src[k].vstride = 0, i.src[k].sub = (u8)(any(16) * 4);
  }
  if (i.op == OP_MAD) i.src[2].type = W;
  if (i.op == OP_ADDC) i.dst.type = i.src[0].type = i.src[1].type = UD;
  i.flag = (u8)(i.first ? any(4) * 2 : some_flag(w));
  i.inverse = any(2);
  if (i.op == OP_SEL) i.predicate = P_NORMAL;
  else if (any(4) == 0) i.predicate = (u8)(1 + any(3));
  if (i.op == OP_CMP || (i.op != OP_SEL && i.op != OP_ADDC && any(6) == 0)) i.cond = (u8)(1 + any(6));
  put(w, i);
}
/** A program goes on with nothing new after so many. */
static u32 most_steps = 60;
static void statements(struct writer *w, u32 many);
static void message(struct writer *w);
static void sample(struct writer *w);
static void statement(struct writer *w) {
  const u32 how = any(w->depth < 4 ? 14 : 8), inner = w->inner, loop_end = w->loop_end;
  if (w->x->steps > most_steps) return;
  if (w->x->links && any(6) == 0) sample(w);
  else if (w->x->memory && any(3) == 0) message(w);
  else if (how < 5) compute(w);
  else if (how < 7 && w->loop_end != ONES) {
    const u32 f = some_flag(w);
    compare(w, f);
    if (any(2)) jump(w, OP_BREAK, f, w->inner, w->loop_end);
    else jump(w, OP_CONT, f, w->inner, w->loop_end);
  } else if (how == 7) {
    // All of them go, or none.
    const u32 over = label(w);
    jump(w, OP_JMPI, any(4) * 2, over, over);
    compute(w);
    compute(w);
    here(w, over);
  } else if (how < 11) {
    const u32 f = some_flag(w), other = label(w), fi = label(w), behind = label(w);
    const bool both = any(2);
    compare(w, f);
    jump(w, OP_IF, f, both ? other : fi, fi);
    w->depth++;
    w->inner = both ? other : fi;
    statements(w, 1 + any(4));
    if (both) {
      jump(w, OP_ELSE, 8, fi, fi);
      here(w, other);
      w->inner = fi;
      statements(w, 1 + any(4));
    }
    here(w, fi);
    jump(w, OP_ENDIF, 8, behind, behind);
    here(w, behind);
    w->depth--;
    w->inner = inner;
  } else if (how == 11) {
    const u32 f = some_flag(w), to = label(w), behind = label(w);
    compare(w, f);
    jump(w, OP_GOTO, f, to, to);
    statements(w, 1 + any(3));
    here(w, to);
    jump(w, OP_JOIN, 8, behind, behind);
    here(w, behind);
  } else {
    const u32 f = some_flag(w), from = label(w), end = label(w), counter = 16 + w->depth;
    struct inst i = with_lanes(OP_MOV, w->x->lanes);
    i.dst = to_grf(D, counter);
    i.src[0] = constant(D, 0);
    put(w, i);
    here(w, from);
    w->inner = w->loop_end = end;
    w->depth++;
    i = with_lanes(OP_ADD, w->x->lanes);
    i.dst = to_grf(D, counter);
    i.src[0] = grf(D, counter);
    i.src[1] = constant(D, 1);
    put(w, i);
    statements(w, 1 + any(4));
    here(w, end);
    // (Who breaks or goes on comes here first: what's done here is done by those who go on. The end's own flag is by the counter.)
    const u32 test = label(w);
    here(w, test);
    jump(w, OP_WHILE, f, from, from);
    // Each lane goes round as often as its own number says, at the most.
    struct inst c = with_lanes(OP_CMP, w->x->lanes);
    c.cond = C_L;
    c.flag = (u8)f;
    c.dst = nowhere(D);
    c.src[0] = grf(D, counter);
    c.src[1] = grf(D, 6);
    // (Before the last thing in the loop.)
    struct inst last = w->x->list[w->x->steps - 1];
    last.inverse = false;
    w->x->steps--;
    w->x->n -= 4;
    w->jumps_n--;
    memset(w->x->code + w->x->n, 0, 16);
    here(w, end);
    put(w, c);
    w->jumps[w->jumps_n].step = w->x->steps;
    w->jumps[w->jumps_n].jip = w->jumps[w->jumps_n].uip = from;
    w->jumps_n++;
    put(w, last);
    w->depth--;
    w->inner = inner;
    w->loop_end = loop_end;
  }
}
static void statements(struct writer *w, u32 many) {
  for (u32 k = 0; k < many; k++) statement(w);
}

/** What a thread sent to somebody who isn't there: that's what's compared of it. */
static struct sent_to {
  u32 lanes, bytes, times;
  _Alignas(4) u8 of[46 * 64];
} sent[2][THREADS];
static bool gets(struct card *c, struct thread *t, const struct message *m) {
  struct sent_to *const s = &sent[side][t->number % THREADS];
  if (m->sfid == TO_GATEWAY) return true;
  s->lanes = m->lanes;
  s->bytes = 0;
  s->times++;
  for (u32 k = 0; k < 2; k++)
    for (u32 n = 0; n < m->from_grfs[k]; n++) memcpy(s->of + s->bytes, m->from[k] + 64 * n, 64), s->bytes += 64;
  // (What comes of it are numbers of a few bits, for the lanes that asked.)
  for (u32 n = 0; m->to != NULL && n < m->to_grfs * 16; n++)
    if (s->lanes >> n % (t->grfs != 0 && m->to_grfs > 1 ? 32 : 16) & 1) ((u32 *)(void *)m->to)[n] = (*(const u32 *)(const void *)(m->from[0] + n * 4 % (m->from_grfs[0] * 64)) >> 1 & 7) + n % 3;
  return true;
}
static void send_it(struct shader *x, u32 from, u32 many, u32 more_from, u32 more, bool ends) {
  struct inst i = with_lanes(OP_SEND, ends ? 8 : x->lanes);
  i.function = ends ? TO_GATEWAY : TO_SAMPLER;
  i.ends = i.no_mask = ends;
  i.descriptor = ends ? 0x02000010 : many << 25;
  i.dst = nowhere(UD);
  i.src[0] = (struct operand){.file = GRF, .nr = (u8)from, .type = UD};
  i.src[1] = more == 0 ? nowhere(UD) : (struct operand){.file = GRF, .nr = (u8)more_from, .type = UD};
  i.second_length = (u8)more;
  if (!add(x, &i)) bug("the test's last message isn't one");
}
/** Has eu.c go on with a thread to its end; false: that's too far off. */
static u8 slm[2][THREADS][4096];
static bool goes_on(struct card *c, struct thread *p, u32 number_of_it) {
  p->slm = slm[side][number_of_it];
  p->slm_bytes = sizeof slm[0][0];
  p->surfaces = GUEST + STATES;
  p->bindless = GUEST + STATES + 0x400;
  p->binding_table = GUEST + STATES + 0x800;
  p->general = GUEST;
  p->job = &job;
  p->kind = "shader";
  p->instructions = p->instruction_base = CODE;
  p->number = number_of_it;
  p->sampler = p->typed = p->pixel = p->urb = p->gateway = p->rays = gets;
  enum ran r = RUNS;
  for (u64 end = p->ran + 60000; r == RUNS && p->ran < end;) r = eu_run(c, p, 4096);
  return r != RUNS;
}
static u32 stopped_for[8], ended_there, anew[2];
/** Memory is the same on both sides; `what` it was that ran. */
static void same_memory(const char *name) {
  for (u32 p = 0; p < MEMORY_BYTES / PAGE; p++) {
    const u32 n = p >= 1024 ? p - 512 : p;
    if ((p < 512 || p >= 1024) && page_is[n] == ONES) continue;
    const u8 *const a = plain + p * PAGE, *const b = (u8 *)shared.map + (p < 512 || p >= 1024 ? page_is[n] : p) * PAGE;
    if (memcmp(a, b, PAGE) == 0) continue;
    u32 at = 0;
    // (What an atomic of floats that aren't numbers gives is none, whichever.)
    while (at < PAGE && same_numbers(F, *(const u32 *)(const void *)(a + at), *(const u32 *)(const void *)(b + at))) at += 4;
    if (at == PAGE) continue;
    check(false, "%s: memory at byte %x of page %x has %02x, not %02x", name, at, p, b[at], a[at]);
    return;
  }
  check(true, " ");
}
/** The threads of a program: on the device, whose rest the CPU does; and all on the CPU. What they send has to be the same. */
static void fill_memory(void);
/** Which of the two memories it is from now on: the CPU keeps in mind where pages are. */
static void on_side(u32 which) {
  side = which;
  eu_memory_forget();
}
/** Has the CPU go on with a thread from where it stopped there. */
static void take_over(struct card *c, const struct shader *x, struct thread *p, u32 t) {
  const struct gpu_left *const left = &((struct gpu_left *)(void *)((u8 *)back.map + LEFTS))[t];
  *p = before[t];
  eu_begin(p);
  p->grfs = x->grfs;
  p->cr0 = x->cr0;
  p->number = t;
  memset(p->grf, 0xee, sizeof p->grf);
  p->job = &job;
  p->instructions = p->instruction_base = CODE;
  // (It begins, and does nothing yet.)
  eu_run(c, p, 0);
  p->ip = left->ip;
  p->left = left->left;
  p->cr0 = left->unused[0];
  memcpy(p->arf + CONTROL, &p->cr0, 4);
  memcpy(p->at, left->at, sizeof p->at);
  memcpy(p->arf + FLAGS, left->flags, 16);
  memcpy(p->arf + ADDRESS, left->address_register, 32);
  for (u32 r = 0; r < GRFS; r++)
    if (came_back(t, r) != NULL) memcpy(p->grf[r], came_back(t, r), 64);
}
/**
 * Threads that stopped at a message to the sampler, but for the last: it's done for them here, and they go on there by a module that begins
 * behind it, as the runtime has it; where most of them are first, and so on.
 */
static u32 links_n;
static void links(struct card *c, const struct shader *x, const char *name) {
  const u32 *const hows = (const u32 *)(const void *)((u8 *)back.map + HOWS);
  struct gpu_left *const lefts = (struct gpu_left *)(void *)((u8 *)back.map + LEFTS);
  for (u32 round = 0; round < 12; round++) {
    u32 at[1024] = {0}, best = 0;
    for (u32 t = 0; t < THREADS; t++) {
      const u32 k = lefts[t].ip / 16;
      if (hows[t] != GPU_STOPPED || lefts[t].why != GPU_BY_CODE || k + 2 >= x->steps || x->list[k].form != FORM_SEND || x->list[k].function != TO_SAMPLER) continue;
      if (++at[k] > at[best]) best = k;
    }
    if (at[best] == 0) return;
    for (u32 t = 0; t < THREADS; t++) {
      if (hows[t] != GPU_STOPPED || lefts[t].ip != best * 16) continue;
      struct thread *const p = &cpu[t];
      take_over(c, x, p, t);
      on_side(1);
      p->sampler = gets;
      eu_run(c, p, 1);
      for (u32 r = 0; r < GRFS; r++)
        if (came_back(t, r) != NULL) memcpy(came_back(t, r), p->grf[r], 64);
      lefts[t].ip = p->ip;
      memcpy(lefts[t].at, p->at, sizeof p->at);
    }
    links_n++;
    char told[80];
    snprintf(told, sizeof told, "%s-from-%x", name, best * 16 + 16);
    if (!run_there(x, told, false, best * 16 + 16)) {
      check(false, "%s can't be: %s", told, made.why);
      return;
    }
  }
}
static void whole(struct card *c, const struct shader *x, const char *name) {
  if (x->memory) fill_memory();
  if (!run_there(x, name, false, 0)) {
    check(false, "%s can't be: %s", name, made.why);
    return;
  }
  memset(sent, 0, sizeof sent);
  bring_code(c, x);
  links(c, x, name);
  for (u32 t = 0; t < THREADS; t++) {
    struct thread *const p = &cpu[t];
    *p = before[t];
    eu_begin(p);
    p->grfs = x->grfs;
    p->cr0 = x->cr0;
    on_side(0);
    if (!goes_on(c, p, t)) continue;
    // And what's left of it by the device.
    const u32 how = ((u32 *)((u8 *)back.map + HOWS))[t];
    const struct gpu_left *const left = &((struct gpu_left *)(void *)((u8 *)back.map + LEFTS))[t];
    if (how == GPU_ENDED) {
      ended_there++;
      check(sent[0][t].times == 0, "%s: thread %u ended on the device, and it should have sent something", name, t);
      continue;
    }
    // One that has done nothing yet may be to begin anew; else it's gone on with from where it stopped.
    const bool begins = how == GPU_AGAIN || (how == GPU_LOST && made.of_thread != 1);
    check(begins || how == GPU_STOPPED, "%s: thread %u ended as %u", name, t, how);
    if (!begins && how != GPU_STOPPED) return;
    if (how == GPU_AGAIN) check(left->why == GPU_PAGE, "%s: thread %u is to be done again, for %u", name, t, left->why);
    if (begins) anew[how == GPU_AGAIN]++;
    else stopped_for[left->why & 7]++;
    if (begins) {
      *p = before[t];
      eu_begin(p);
      p->grfs = x->grfs;
      p->cr0 = x->cr0;
    } else take_over(c, x, p, t);
    on_side(1);
    memcpy(slm[1][t], (u8 *)back.map + SLM + t * x->slm, x->slm);
    const u32 ip = begins ? 0 : left->ip;
    check(goes_on(c, p, t), "%s: thread %u, which stopped at byte %x (%u), doesn't end on the CPU", name, t, ip, left->why);
    const struct sent_to *const a = &sent[0][t], *const b = &sent[1][t];
    u32 at = 0;
    while (at < a->bytes && same_numbers(F, *(const u32 *)(const void *)(a->of + at), *(const u32 *)(const void *)(b->of + at))) at += 4;
    if (a->times == b->times && a->lanes == b->lanes && at == a->bytes) continue;
    check(false, "%s: thread %u of lanes %08x stopped at byte %x (%u): it sent %u times (not %u) for lanes %x (%x), and byte %u of that is %08x, not %08x", name, t,
          before[t].lanes, ip, left->why, b->times, a->times, b->lanes, a->lanes, at, *(const u32 *)(const void *)(b->of + at), *(const u32 *)(const void *)(a->of + at));
    if (loud) {
      printf("lanes are at");
      for (u32 k = 0; k < x->lanes; k++) printf(" %x", left->at[k]);
      printf(", left %x, flags %08x %08x %08x %08x (%08x %08x %08x %08x at first); the way it went on the CPU:\n", left->left, left->flags[0], left->flags[1], left->flags[2], left->flags[3],
             ((u32 *)before[t].grf[4])[0], ((u32 *)before[t].grf[4])[1], ((u32 *)before[t].grf[4])[2], ((u32 *)before[t].grf[4])[3]);
      *p = before[t];
      eu_begin(p);
      p->grfs = x->grfs;
      p->job = &job;
      p->instructions = p->instruction_base = CODE;
      p->sampler = p->gateway = gets;
      for (u32 k = 0; k < 80 && eu_run(c, p, 1) == RUNS; k++) {
        u32 here_now = 0;
        for (u32 n = 0; n < x->lanes; n++) here_now |= (u32)(p->at[n] == p->ip) << n;
        printf("%x:%x ", p->ip, here_now & p->lanes & ~p->left);
      }
      putchar('\n');
    }
    list(x);
    return;
  }
  const int failed = failures;
  if (x->memory) same_memory(name);
  if (failures != failed) list(x);
}
static void fill_memory(void);
static void make_smaller(struct card *c, struct shader *x, const char *name) {
  const bool told = loud;
  loud = false;
  for (u32 k = 0; k + 2 < x->steps; k++) {
    const struct inst was = x->list[k];
    x->list[k] = (struct inst){.op = OP_NOP, .form = FORM_NOP, .bytes = 16, .lanes = 1};
    eu_encode(&x->list[k], x->code + 4 * k);
    const int before_it = failures;
    failures = 100;
    whole(c, x, name);
    if (failures == 100) {
      x->list[k] = was;
      eu_encode(&was, x->code + 4 * k);
    }
    failures = before_it;
  }
  loud = told;
  whole(c, x, name);
}
/** What threads find: numbers of all sorts, states of surfaces, and pages here and there. */
static void fill_memory(void) {
  static u64 was;
  if (was == 0) was = 1;
  const u64 seed_then = seed;
  for (u32 n = 0; n < 1024; n++) page_is[n] = ONES;
  // (Pages of the first region lie in the device's first, in another order; the third's in its third.)
  for (u32 n = 0; n < 2 * THREADS; n++) {
    page_is[n] = (n * 37 + 11) % 512;
    only_read[n] = n % 11 == 5;
    if (n % 41 == 7) page_is[n] = ONES;
  }
  for (u32 n = 0; n < 8; n++) page_is[512 + n] = 1024 + (n * 5 + 3) % 512;
  for (u32 at = 0; at < MEMORY_BYTES; at += 4) {
    if (at >= WINDOW * THREADS && at < REGION) at = REGION;
    if (at >= REGION + WINDOW * THREADS && at < STATES) at = STATES;
    if (at >= DATA + DATA_BYTES) break;
    const u32 v = number(any(2) ? D : F);
    memcpy(plain + at, &v, 4);
  }
  // Buffers of sizes that end somewhere (the last isn't there), scratch memory of 512 bytes a thread, and none.
  memset(plain + STATES, 0, PAGE);
  for (u32 n = 0; n < 8; n++) {
    u32 w[16] = {0};
    const u32 bytes = n == 0 ? DATA_BYTES : 64 + n * 100 * 4;
    u64 at = GUEST + DATA + (n & 3) * PAGE - (n == 3 ? 64 : 0);
    w[0] = (n == 6 ? 6u : n == 5 ? 7u : 4u) << 29;
    w[2] = ((bytes - 1) & 127) | ((bytes - 1) >> 7 & 0x3fff) << 16;
    w[3] = (bytes - 1) >> 21 << 21;
    if (n == 6) w[2] = 0, w[3] = 511, at = GUEST + REGION + 0x100000;
    w[8] = (u32)at;
    w[9] = (u32)(at >> 32);
    memcpy(plain + STATES + n * 64, w, 64);
    memcpy(plain + STATES + 0x400 + n * 64, w, 64);
    const u32 slot = n * 64;
    memcpy(plain + STATES + 0x800 + n * 4, &slot, 4);
  }
  seed = seed_then;
  for (u32 p = 0; p < MEMORY_BYTES / PAGE; p++) {
    const u32 n = p >= 1024 ? p - 512 : p;
    if (p >= 512 && p < 1024) memcpy((u8 *)shared.map + p * PAGE, plain + p * PAGE, PAGE);
    else if (page_is[n] != ONES) memcpy((u8 *)shared.map + page_is[n] * PAGE, plain + p * PAGE, PAGE);
  }
  memset(slm, 0, sizeof slm);
}
/** Where the registers for messages are: addresses of 64 bits, of the thread's own pages and its part of the large region; within
 *  buffers and shared memory, of 32. */
enum { AT_PAGES = 20, AT_REGION = 24, AT_BUFFER = 28, AT_SCRATCH, AT_SHARED };
/** A message for memory. r8 to r15 is what's sent and what comes. */
static void message(struct writer *w) {
  const u32 lanes = w->x->lanes, how = any(12);
  struct inst i = with_lanes(OP_SEND, lanes);
  static const u8 KINDS[] = {2, 2, 2, 2, 3, 4, 5, 6, 0, 1};
  u32 kind = KINDS[any(COUNT(KINDS))];
  static const u8 IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0};
  const bool shared_one = how < 3 && w->x->slm != 0, buffer = !shared_one && how < 6, turned = !shared_one && any(6) == 0;
  bool store = any(2), atomics = !turned && !buffer && any(5) == 0;
  // (Buffers but the scratch one have what all threads see: it's only read.)
  u32 surface = any(8);
  if (buffer && store) surface = 6;
  if (buffer && surface == 7) surface = 0;
  // (No sums of floats: what comes of one that isn't a number is told apart by integers.)
  static const u8 ATOMICS[] = {8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21, 22, 23, 24, 25, 26};
  u32 op = atomics ? ATOMICS[any(COUNT(ATOMICS))] : any(2) ? store ? 6 : 2 : store ? 4 : 0;
  u32 many_code = any(4), mask = 1 + any(15), many = many_code + 1;
  if (turned) {
    op = store ? 4 : 0;
    kind = any(3) ? 2 : 3;
    many_code = any(kind == 2 ? 7 : 6);
    static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
    many = NUMBERS[many_code];
    i = with_lanes(OP_SEND, 1);
    i.no_mask = true;
  } else if (op == 2 || op == 6) many = (u32)__builtin_popcount(mask), many_code = mask;
  if (atomics) {
    kind = gpu_device_can(device)->atomics64 && !shared_one && any(4) == 0 && (op < 19 || op > 23) ? 3 : 2;
    many = 1, many_code = 0;
  }
  const u32 room = IN_REGISTERS[kind], step = ((lanes > 16 ? 32 : 16) * room + 63) / 64;
  const u32 grfs = turned ? (many * room + 63) / 64 : many * step;
  if (grfs > 8) return;
  const u32 given = atomics ? (op == 18 || op == 23 ? 2 : op < 11 ? 0 : 1) * step : store ? grfs : 0;
  const bool answer = atomics ? any(3) != 0 : !store;
  i.function = shared_one ? TO_SLM : TO_UGM;
  i.bindless = !shared_one;
  const u32 wide = shared_one || buffer ? 2 : 3, addresses = turned ? 1 : wide == 3 ? (lanes * 8 + 63) / 64 : (lanes * 4 + 63) / 64;
  const u32 where = shared_one ? AT_SHARED : buffer ? surface == 6 ? AT_SCRATCH : AT_BUFFER : any(2) ? AT_PAGES : AT_REGION;
  const u32 by = !buffer ? 0 : 1 + any(3);
  i.descriptor = op | wide << 7 | kind << 9 | many_code << 12 | (turned ? 1u << 15 : 0) | (answer ? (atomics ? step : grfs) << 20 : 0) | addresses << 25 | by << 29;
  if (buffer && by == 3) i.extended = surface << 24;
  else if (buffer) {
    // (Said by the instruction there's no room for all of it: a0 has it, as in Mesa's code.)
    const u32 a = any(8);
    struct inst move_it = with_lanes(OP_MOV, 1);
    move_it.no_mask = true;
    move_it.dst = (struct operand){.file = ARF, .nr = A_ADDRESS << 4, .sub = (u8)(4 * a), .type = UD, .hstride = 1};
    move_it.src[0] = constant(UD, surface << 6);
    put(w, move_it);
    i.extended_in_a0 = true;
    i.extended_from = (u8)(4 * a);
    // (An offset of a few numbers.)
    if (any(3) == 0) i.extra = (u32)any(4) << 14;
  } else if (any(4) == 0) i.extended = (u32)(8 * any(4)) << 12;
  if (i.no_mask == false && any(4) == 0) i.predicate = P_NORMAL, i.flag = (u8)some_flag(w), i.inverse = any(2);
  i.dst = answer ? (struct operand){.file = GRF, .nr = 8, .type = UD} : nowhere(UD);
  i.src[0] = (struct operand){.file = GRF, .nr = (u8)where, .type = UD};
  i.src[1] = given == 0 ? nowhere(UD) : (struct operand){.file = GRF, .nr = (u8)(8 + any(8 - given + 1)), .type = UD};
  i.second_length = (u8)given;
  // (The extended descriptor's lower bits are the second length, where it isn't said by itself.)
  if (eu_refuses(&i, 128) != NULL) return;
  put(w, i);
}
/** One to the sampler, as the test has it: some registers, and some that come back. */
static void sample(struct writer *w) {
  const u32 many = w->x->lanes > 16 ? 2 : 1, from = any(4), some = 1 + any(2);
  struct inst i = with_lanes(OP_SEND, w->x->lanes);
  i.function = TO_SAMPLER;
  i.descriptor = some * many << 25 | many << 20;
  i.dst = (struct operand){.file = GRF, .nr = (u8)(8 + any(6)), .type = UD};
  i.src[0] = (struct operand){.file = GRF, .nr = (u8)(8 + from), .type = UD};
  i.src[1] = nowhere(UD);
  if (any(4) == 0) i.predicate = P_NORMAL, i.flag = (u8)some_flag(w), i.inverse = any(2);
  put(w, i);
}
static void programs(struct card *c, u32 many, bool wild, bool memory, bool linked) {
  static struct shader x;
  char name[80];
  for (u32 n = 0; n < many; n++) {
    memset(&x, 0, sizeof x);
    x.grfs = 128;
    choose_width(n);
    if (memory && width == 32) width = 16;
    x.lanes = width;
    x.cr0 = 0;
    x.memory = memory;
    x.links = linked;
    // (Threads with shared memory are a group: one that isn't may be to begin anew.)
    x.slm = memory && n % 2 == 0 ? sizeof slm[0][0] : 0;
    struct writer w = {.x = &x, .loop_end = ONES};
    w.inner = w.end = label(&w);
    for (u32 f = 0; f < 4; f++) {
      struct inst i = move(UD, ARF, A_FLAG << 4 | f, 4, 1);
      i.src[0].sub = (u8)(f * 4);
      put(&w, i);
    }
    most_steps = memory ? 20 : 60;
    if (!wild) statements(&w, 3 + any(8));
    else {
      static const u8 JUMPS[] = {OP_IF, OP_ELSE, OP_ENDIF, OP_WHILE, OP_BREAK, OP_CONT, OP_HALT, OP_GOTO, OP_JOIN, OP_JMPI, OP_BRC, OP_BRD};
      const u32 length_of_it = 10 + any(30);
      u32 places[64];
      for (u32 k = 0; k < length_of_it; k++) places[k] = label(&w);
      for (u32 k = 0; k < length_of_it; k++) {
        here(&w, places[k]);
        // (Backwards only now and then: most of those never end.)
        const u32 ahead = k + 1 + any(length_of_it - k), a = any(6) == 0 ? any(length_of_it) : ahead, further = a + any(length_of_it - (a < length_of_it ? a : 0) + 1);
        const u32 to = a >= length_of_it ? w.end : places[a], uip = further >= length_of_it ? w.end : places[further];
        if (any(3) == 0) jump(&w, JUMPS[any(COUNT(JUMPS))], any(4) ? some_flag(&w) : 8, to, uip);
        else compute(&w);
      }
    }
    here(&w, w.end);
    send_it(&x, 8, 8, 16, 8, false);
    send_it(&x, 0, 1, 0, 0, true);
    patch(&w);
    for (u32 t = 0; t < THREADS; t++) {
      memset(&before[t], 0, sizeof before[t]);
      before[t].lanes = (t % 4 == 0 ? ONES : bits32()) & (width == 32 ? ONES : BIT(width) - 1);
      if (before[t].lanes == 0) before[t].lanes = 1;
      for (u32 at = 0; at < 128 * 16; at++) ((u32 *)before[t].grf)[at] = at / 16 == 6 ? any(6) : any(2) ? any(8) : number(D);
    }
    for (u32 t = 0; t < THREADS && memory; t++) {
      // (No two lanes write to the same place in one message, as nobody knows who'd be the last.)
      const u32 mix = any(64) * 2 + 1, first = any(128), by = any(16) * 4, orderly = any(3);
      for (u32 lane = 0; lane < 16; lane++) {
        // Most lie well within; now and then one goes over a page's end, or isn't at a multiple.
        const u32 slot = (lane * mix + first) % 126, odd = any(400) == 0 ? any(8) : 0;
        const u64 a = GUEST + t * WINDOW + (orderly == 0 ? lane : slot) * 64 + by + odd, b = GUEST + REGION + t * WINDOW + slot * 64 + by;
        const u32 d = any(8) == 0 ? any(DATA_BYTES) & ~3u : any(120) * 4, e = lane * 256 + any(48) * 4 + (any(300) == 0 ? 4096 : 0) + (1u << 28);
        const u32 f = (lane * mix + first) % 16 * 32;
        memcpy((u8 *)before[t].grf + AT_PAGES * 64 + lane * 8, &a, 8);
        memcpy((u8 *)before[t].grf + AT_REGION * 64 + lane * 8, &b, 8);
        memcpy((u8 *)before[t].grf + AT_BUFFER * 64 + lane * 4, &d, 4);
        memcpy((u8 *)before[t].grf + AT_SCRATCH * 64 + lane * 4, &f, 4);
        memcpy((u8 *)before[t].grf + AT_SHARED * 64 + lane * 4, &e, 4);
      }
    }
    snprintf(name, sizeof name, "%s%u", wild ? "wild" : memory ? "memory" : linked ? "links" : "program", n);
    const int failed = failures;
    if (only_one == ONES || only_one == n) whole(c, &x, name);
    if (smaller && failures != failed) make_smaller(c, &x, name);
  }
}

/**
 * What real programs cost: files with a struct gpu_ask and the code behind it, as a runtime asked for them (gpu_code -p FILE...). Each is made
 * in both forms, from its beginning and from behind each message to the sampler, and given to the device's compiler; whatever that says of it
 * by itself (INTEL_DEBUG=cs) comes between.
 */
static void cost(const char *path, bool looked) {
  struct gpu_ask ask;
  FILE *const f = fopen(path, "rb");
  if (f == NULL || fread(&ask, sizeof ask, 1, f) != 1 || ask.bytes > 1 << 20) bug("%s isn't a program", path);
  u8 *const code = calloc(1, ask.bytes + 16);
  if (code == NULL || fread(code, 1, ask.bytes + 16, f) != ask.bytes + 16) bug("%s ends too soon", path);
  fclose(f);
  ask.code = code;
  ask.can = gpu_device_can(device);
  const char *const name = strrchr(path, '/') != NULL ? strrchr(path, '/') + 1 : path;
  struct inst listed;
  for (u32 ip = 0; ip < ask.bytes && loud && eu_decode((const u32 *)(const void *)(code + ip), &listed) == NULL; ip += listed.bytes) {
    char text[200];
    eu_text(&listed, text, sizeof text);
    struct gc g = {.a = &ask};
    const char *const why = listed.form == FORM_SEND ? gc_send_cannot(&g, &listed, ip) : NULL;
    printf("%4x %s%s%s\n", ip, text, why != NULL ? "   <-- stops: " : "", why != NULL ? why : "");
  }
  u32 number_of_it = 0;
  for (u32 ip = 0; ip < ask.bytes || ip == 0;) {
    // (ip: where it's to begin; then the next message to the sampler's end.)
    ask.from = ip;
    const bool wanted = only_one == ONES || only_one == number_of_it;
    number_of_it++;
    for (u32 k = 0; k < 2 && wanted; k++) {
      if (form != 0 && form != (k == 0 ? GC_LANES : GC_THREADS)) continue;
      struct gpu_made m;
      const double from = seconds();
      const bool good = gc_make(&ask, &m, k == 0 ? GC_LANES : GC_THREADS);
      const double made_in = seconds() - from;
      printf("%s of %u bytes from %x, %s: ", name, ask.bytes, ip, k == 0 ? "lanes" : "threads");
      if (!good) {
        printf("no: %s\n", m.why);
        continue;
      }
      if (looked) {
        FILE *const o = fopen("tmp/cost.spv", "wb");
        if (o == NULL) bug("no tmp/cost.spv");
        fwrite(m.words, 4, m.count, o);
        fclose(o);
        check(system("spirv-val --target-env vulkan1.3 --scalar-block-layout tmp/cost.spv") == 0, "%s: spirv-val doesn't take it", name);
      }
      printf("%u bytes made in %.1f ms\n", m.count * 4, made_in * 1000);
      fflush(stdout);
      const double then = seconds();
      struct gpu_pipeline *const p = gpu_pipeline_new(device, m.words, m.count, m.subgroup, NULL, 0);
      free(m.words);
      printf("%s compiled in %.3f s\n", p != NULL ? "" : "not", seconds() - then);
      fflush(stdout);
      if (p != NULL) gpu_pipeline_free(device, p);
    }
    struct inst i;
    for (;;) {
      if (ip >= ask.bytes || eu_decode((const u32 *)(const void *)(code + ip), &i) != NULL) {
        ip = ask.bytes;
        break;
      }
      ip += i.bytes;
      if (i.form == FORM_SEND && i.function == TO_SAMPLER && !i.ends) break;
    }
    if (ip == 0) break;
  }
  free(code);
}
int main(int argc, char **args) {
  static struct card card;
  u32 many = 0;
  const char *name = "llvmpipe", *only = NULL;
  int costs = 0;
  for (int k = 1; k < argc; k++) {
    if (strcmp(args[k], "-d") == 0 && k + 1 < argc) name = args[++k];
    else if (strcmp(args[k], "-n") == 0 && k + 1 < argc) many = (u32)atol(args[++k]);
    else if (strcmp(args[k], "-w") == 0 && k + 1 < argc) write_to = args[++k];
    else if (strcmp(args[k], "-k") == 0 && k + 1 < argc) length = (u32)atol(args[++k]);
    else if (strcmp(args[k], "-o") == 0 && k + 1 < argc) only_one = (u32)atol(args[++k]);
    else if (strcmp(args[k], "-L") == 0) form = GC_LANES;
    else if (strcmp(args[k], "-T") == 0) form = GC_THREADS;
    else if (strcmp(args[k], "-p") == 0) {
      costs = k + 1;
      break;
    } else if (strcmp(args[k], "-W") == 0 && k + 1 < argc) only_width = (u32)atol(args[++k]);
    else if (strcmp(args[k], "-m") == 0) smaller = true;
    else if (strcmp(args[k], "-v") == 0) validate = true;
    else if (strcmp(args[k], "-l") == 0) loud = true;
    else only = args[k];
  }
  if (getenv("EU_SEED") != NULL) seed = (u64)atol(getenv("EU_SEED")) + 1;
  char why[200];
  device = gpu_device_open(name, why, sizeof why);
  if (device == NULL) {
    printf("gpu_code: nothing's tried, as there's no device %s: %s\n", name, why);
    return 0;
  }
  if (!gpu_buffer_new(device, &near, 4 * MIB, GPU_FAR) || !gpu_buffer_new(device, &back, 4 * MIB, GPU_FAR) ||
      !gpu_buffer_new(device, &shared, MEMORY_BYTES, GPU_FAR))
    bug("no memory of the device's");
  if (costs != 0) {
    for (int k = costs; k < argc; k++) cost(args[k], validate);
    gpu_device_close(device);
    return failures != 0;
  }
  regions[regions_n++] = (struct region){CODE, 16 * PAGE, aligned_alloc(PAGE, 16 * PAGE)};
  plain = calloc(1, MEMORY_BYTES);
  eu_new(&card);
  // (What's compared with is the plain way: eu.c's jumps and eu_slow.c's arithmetic, not what the CPU's own translator makes of them.)
  eu_ways.jit = NOT_TRANSLATED;
  if (only == NULL && many == 0) {
    // (`make test`: a little of everything, in both forms, as llvmpipe takes seconds for some of them.)
    static const u32 FORMS[] = {GC_LANES, GC_THREADS};
    length = 6;
    for (u32 k = 0; k < COUNT(FORMS); k++) {
      form = FORMS[k];
      only_width = form == GC_THREADS && gpu_device_can(device)->subgroup_most < 16 ? 8 : 0;
      instructions(&card, 2, false);
      instructions(&card, 1, true);
      programs(&card, 1, false, false, false);
      programs(&card, form == GC_LANES ? 6 : 3, true, false, false);
      programs(&card, 2, false, true, false);
      programs(&card, 2, false, true, true);
    }
  }
#define WANTED(kind) (many != 0 && (only == NULL || strcmp(only, kind) == 0))
  if (many == 0 && only != NULL) many = 6;
  if (WANTED("instructions")) instructions(&card, many, false);
  if (WANTED("functions")) instructions(&card, only == NULL ? 1 : many, true);
  if (WANTED("programs")) programs(&card, many, false, false, false);
  if (WANTED("wild")) programs(&card, many, true, false, false);
  if (WANTED("memory")) programs(&card, many, false, true, false);
  if (WANTED("links")) programs(&card, many, false, false, true);
  if (WANTED("both")) programs(&card, many, false, true, true);
#undef WANTED
  u32 kinds = 0, done = 0;
  for (u32 n = 0; n < COUNT(done_of); n++) kinds += done_of[n] != 0, done += done_of[n];
  static const char *const NAMES[16] = {[M_INV] = "inv", [M_LOG] = "log", [M_EXP] = "exp", [M_SQRT] = "sqrt", [M_RSQ] = "rsq", [M_SIN] = "sin", [M_COS] = "cos"};
  for (u32 f = 0; f < 16; f++)
    if (NAMES[f] != NULL && furthest[f][0] != 0) printf("%s is at most %u units in the last place off (%08x, not %08x)\n", NAMES[f], furthest[f][0], furthest[f][2], furthest[f][1]);
  if (log_off > 0) printf("log is at most %.2g off where that's more than 8 units, near 0\n", log_off);
  for (u32 f = 0; f < 2; f++)
    for (u32 k = 0; k < COUNT(ANGLES); k++) {
      if (trig[f][k].n == 0) continue;
      printf("%s up to %g: at most %.2g off, and %u units in the last place where it's more than 0.1 (%u that differ)\n", f ? "cos" : "sin", (double)ANGLES[k], trig[f][k].off,
             trig[f][k].units, trig[f][k].n);
      check(k > 1 || trig[f][k].off < 1e-3, "%s is too far off", f ? "cos" : "sin");
    }
  printf("gpu_code: of threads of whole programs %u ended there, %u stopped by code, %u for a page, %u as it took long, %u for something odd\n", ended_there, stopped_for[0],
         stopped_for[1], stopped_for[2], stopped_for[3]);
  if (links_n != 0) printf("gpu_code: %u times threads went on behind a message to the sampler\n", links_n);
  printf("gpu_code: %u modules have an invocation for each lane; %u threads were to begin anew for a page, and %u by the CPU\n", by_lanes, anew[1], anew[0]);
  printf("gpu_code: %s: %u instructions of %u kinds, %u programs that stopped early; %.1f s for %.1f million words of SPIR-V, %.2f ms on the device\n",
         gpu_device_name(device), done, kinds, refused_n, compiling, (double)words_made * 1e-6, (double)gpu_time * 1e-6);
  gpu_buffer_free(device, &near);
  gpu_buffer_free(device, &back);
  gpu_buffer_free(device, &shared);
  gpu_device_close(device);
  printf("gpu_code: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
