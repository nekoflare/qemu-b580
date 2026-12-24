// Writes SPIR-V: sections, types and constants once each, numbers for results.
// What's constant is worked out on the way, as much of what's made of an EU's
// instructions is: which bit of a flag, how far to shift.
#include "gpu_code_spirv.h"
#include <stdlib.h>
#include <string.h>

static void add(struct words *w, u32 v) {
  if (w->n == w->room) {
    w->room = w->room == 0 ? 256 : 2 * w->room;
    w->at = realloc(w->at, w->room * sizeof *w->at);
    if (w->at == NULL) bug("no memory for SPIR-V");
  }
  w->at[w->n++] = v;
}
void spv_put(struct spirv *s, enum spv_part part, u32 op, const u32 *words, u32 n) {
  add(&s->part[part], (n + 1) << 16 | op);
  for (u32 k = 0; k < n; k++) add(&s->part[part], words[k]);
}
u32 spv_make(struct spirv *s, u32 op, u32 type, const u32 *words, u32 n) {
  const u32 id = s->ids++;
  add(&s->part[BODY], (n + 3) << 16 | op);
  add(&s->part[BODY], type);
  add(&s->part[BODY], id);
  for (u32 k = 0; k < n; k++) add(&s->part[BODY], words[k]);
  return id;
}
static u32 hash(u32 op, u32 type, const u32 *words, u32 n) {
  u32 h = op * 0x9e3779b1u ^ type;
  for (u32 k = 0; k < n; k++) h = (h ^ words[k]) * 0x01000193u ^ h >> 15;
  return h ^ h >> 13;
}
/** (Constants have their type before their number, types nothing.) */
u32 spv_once(struct spirv *s, u32 op, u32 type, const u32 *words, u32 n) {
  struct words *const g = &s->part[GLOBALS];
  if (2 * s->seen_n >= s->seen_room) {
    const u32 room = s->seen_room == 0 ? 1024 : 2 * s->seen_room;
    u32 *const more = calloc(room, sizeof *more);
    if (more == NULL) bug("no memory for SPIR-V");
    for (u32 k = 0; k < s->seen_room; k++) {
      if (s->seen[k] == 0) continue;
      const u32 *const w = &g->at[s->seen[k] - 1], o = w[0] & 0xffff, typed = o == OpUndef || (o >= OpConstantTrue && o <= OpConstantNull);
      u32 h = hash(o, typed ? w[1] : 0, w + 2 + typed, (w[0] >> 16) - 2 - typed);
      while (more[h % room] != 0) h++;
      more[h % room] = s->seen[k];
    }
    free(s->seen);
    s->seen = more;
    s->seen_room = room;
  }
  const u32 typed = type != 0;
  u32 h = hash(op, type, words, n);
  for (; s->seen[h % s->seen_room] != 0; h++) {
    const u32 *const w = &g->at[s->seen[h % s->seen_room] - 1];
    if (w[0] != ((n + 2 + typed) << 16 | op) || (typed && w[1] != type)) continue;
    if (n == 0 || memcmp(w + 2 + typed, words, n * 4) == 0) return w[1 + typed];
  }
  s->seen[h % s->seen_room] = g->n + 1;
  s->seen_n++;
  const u32 id = s->ids++;
  add(g, (n + 2 + typed) << 16 | op);
  if (typed) add(g, type);
  add(g, id);
  for (u32 k = 0; k < n; k++) add(g, words[k]);
  return id;
}

/** Words of a text, the end's 0 among them. */
static u32 text(u32 *to, const char *from) {
  const u32 n = (u32)strlen(from) / 4 + 1;
  memset(to, 0, n * 4);
  memcpy(to, from, strlen(from));
  return n;
}
void spv_new(struct spirv *s) {
  memset(s, 0, sizeof *s);
  s->ids = 1;
  u32 name[8];
  s->glsl = s->ids++;
  name[0] = s->glsl;
  spv_put(s, IMPORTS, OpExtInstImport, name, 1 + text(name + 1, "GLSL.std.450"));
  spv_capability(s, CanShader);
  spv_capability(s, CanPhysicalAddresses);
  // (Physical addresses of 64 bits, and GLSL's memory model.)
  PUT(s, MODEL, OpMemoryModel, 5348, 1);
}
void spv_free(struct spirv *s) {
  for (u32 p = 0; p < PARTS; p++) free(s->part[p].at);
  free(s->interface.at);
  free(s->seen);
  free(s->known);
  memset(s, 0, sizeof *s);
}
u32 *spv_whole(struct spirv *s, u32 main, u32 *count) {
  u32 name[2];
  text(name, "main");
  add(&s->part[ENTRY], (5 + s->interface.n) << 16 | OpEntryPoint);
  // (GLCompute.)
  add(&s->part[ENTRY], 5);
  add(&s->part[ENTRY], main);
  add(&s->part[ENTRY], name[0]);
  add(&s->part[ENTRY], name[1]);
  for (u32 k = 0; k < s->interface.n; k++) add(&s->part[ENTRY], s->interface.at[k]);
  // main()'s first two instructions come before its variables: they begin the body.
  const u32 head = 5 + 2;
  u32 n = 5;
  for (u32 p = 0; p < PARTS; p++) n += s->part[p].n;
  u32 *const to = malloc(n * 4);
  if (to == NULL) bug("no memory for SPIR-V");
  const u32 first[5] = {0x07230203, 0x00010600, 0, s->ids, 0};
  memcpy(to, first, sizeof first);
  u32 at = 5;
  for (u32 p = 0; p < LOCALS; p++) {
    if (s->part[p].n > 0) memcpy(to + at, s->part[p].at, s->part[p].n * 4);
    at += s->part[p].n;
  }
  const struct words *const body = &s->part[BODY];
  memcpy(to + at, body->at, head * 4);
  at += head;
  for (u32 p = LOCALS; p < BODY; p++) {
    if (s->part[p].n > 0) memcpy(to + at, s->part[p].at, s->part[p].n * 4);
    at += s->part[p].n;
  }
  memcpy(to + at, body->at + head, (body->n - head) * 4);
  *count = n;
  return to;
}

void spv_capability(struct spirv *s, u32 capability) {
  const struct words *const w = &s->part[CAPABILITIES];
  for (u32 k = 1; k < w->n; k += 2)
    if (w->at[k] == capability) return;
  PUT(s, CAPABILITIES, OpCapability, capability);
}
void spv_extension(struct spirv *s, const char *name) {
  u32 w[16];
  const u32 n = text(w, name);
  const struct words *const e = &s->part[EXTENSIONS];
  for (u32 k = 0; k < e->n; k += e->at[k] >> 16)
    if (e->at[k] >> 16 == n + 1 && memcmp(&e->at[k + 1], w, n * 4) == 0) return;
  spv_put(s, EXTENSIONS, OpExtension, w, n);
}

// ------------------------------------------------------- types and constants

u32 spv_type(struct spirv *s, enum spv_type t) {
  if (s->types[t] != 0) return s->types[t];
  u32 id = 0;
  switch (t) {
  case VOID_: id = spv_once(s, OpTypeVoid, 0, NULL, 0); break;
  case BOOL_: id = spv_once(s, OpTypeBool, 0, NULL, 0); break;
  case U8_:
    spv_capability(s, CanInt8);
    id = ONCE(s, OpTypeInt, 0, 8, 0);
    break;
  case U16_:
    spv_capability(s, CanInt16);
    id = ONCE(s, OpTypeInt, 0, 16, 0);
    break;
  case U32_: id = ONCE(s, OpTypeInt, 0, 32, 0); break;
  case U64_:
    spv_capability(s, CanInt64);
    id = ONCE(s, OpTypeInt, 0, 64, 0);
    break;
  case F16_:
    spv_capability(s, CanFloat16);
    id = ONCE(s, OpTypeFloat, 0, 16);
    break;
  case F32_: id = ONCE(s, OpTypeFloat, 0, 32); break;
  case F64_:
    spv_capability(s, CanFloat64);
    id = ONCE(s, OpTypeFloat, 0, 64);
    break;
  case V2_: id = ONCE(s, OpTypeVector, 0, spv_type(s, U32_), 2); break;
  case V3_: id = ONCE(s, OpTypeVector, 0, spv_type(s, U32_), 3); break;
  case V4_: id = ONCE(s, OpTypeVector, 0, spv_type(s, U32_), 4); break;
  default: bug("no such type");
  }
  return s->types[t] = id;
}
u32 spv_pointer(struct spirv *s, enum spv_storage storage, u32 type) { return ONCE(s, OpTypePointer, 0, storage, type); }
u32 spv_array(struct spirv *s, u32 type, u32 n, u32 stride) {
  const u32 count = spv_u32(s, n), mine = s->ids, id = ONCE(s, OpTypeArray, 0, type, count);
  if (id >= mine && stride != 0) PUT(s, MARKS, OpDecorate, id, MarkArrayStride, stride);
  return id;
}
u32 spv_struct(struct spirv *s, const u32 *types, const u32 *offsets, u32 n) {
  // (Each is one of its own.)
  const u32 id = s->ids++;
  add(&s->part[GLOBALS], (n + 2) << 16 | OpTypeStruct);
  add(&s->part[GLOBALS], id);
  for (u32 k = 0; k < n; k++) add(&s->part[GLOBALS], types[k]);
  if (offsets == NULL) return id;
  PUT(s, MARKS, OpDecorate, id, MarkBlock);
  for (u32 k = 0; k < n; k++) PUT(s, MARKS, OpMemberDecorate, id, k, MarkOffset, offsets[k]);
  return id;
}
u32 spv_local(struct spirv *s, u32 type) {
  const u32 pointer = spv_pointer(s, InFunction, type), id = s->ids++;
  PUT(s, LOCALS, OpVariable, pointer, id, InFunction);
  return id;
}
u32 spv_local_of(struct spirv *s, u32 type, u32 value) {
  const u32 pointer = spv_pointer(s, InFunction, type), id = s->ids++;
  PUT(s, LOCALS, OpVariable, pointer, id, InFunction, value);
  return id;
}
u32 spv_global(struct spirv *s, enum spv_storage storage, u32 type) {
  const u32 pointer = spv_pointer(s, storage, type), id = s->ids++;
  PUT(s, GLOBALS, OpVariable, pointer, id, storage);
  add(&s->interface, id);
  return id;
}
u32 spv_builtin(struct spirv *s, enum spv_builtin b, u32 type) {
  const u32 id = spv_global(s, InInput, type);
  PUT(s, MARKS, OpDecorate, id, MarkBuiltIn, b);
  return id;
}
u32 spv_undef(struct spirv *s, u32 type) { return spv_once(s, OpUndef, type, NULL, 0); }

static u32 note(struct spirv *s, u32 id, u32 is, u32 v) {
  if (id >= s->known_room) {
    const u32 room = 2 * id + 1024;
    s->known = realloc(s->known, room * sizeof *s->known);
    if (s->known == NULL) bug("no memory for SPIR-V");
    memset(s->known + s->known_room, 0, (room - s->known_room) * sizeof *s->known);
    s->known_room = room;
  }
  s->known[id] = (struct known){is, v};
  return id;
}
u32 spv_u32(struct spirv *s, u32 v) {
  const u32 type = spv_type(s, U32_);
  return note(s, ONCE(s, OpConstant, type, v), 1, v);
}
u32 spv_u64(struct spirv *s, u64 v) {
  const u32 type = spv_type(s, U64_);
  return ONCE(s, OpConstant, type, (u32)v, (u32)(v >> 32));
}
u32 spv_f32(struct spirv *s, float v) {
  u32 b;
  memcpy(&b, &v, 4);
  const u32 type = spv_type(s, F32_);
  return ONCE(s, OpConstant, type, b);
}
u32 spv_f64(struct spirv *s, double v) {
  u64 b;
  memcpy(&b, &v, 8);
  const u32 type = spv_type(s, F64_);
  return ONCE(s, OpConstant, type, (u32)b, (u32)(b >> 32));
}
u32 spv_bool(struct spirv *s, bool v) {
  const u32 type = spv_type(s, BOOL_);
  return note(s, spv_once(s, v ? OpConstantTrue : OpConstantFalse, type, NULL, 0), 2, v);
}
bool spv_known(const struct spirv *s, u32 id, u32 *v) {
  if (id >= s->known_room || s->known[id].is == 0) return false;
  *v = s->known[id].v;
  return true;
}

// ------------------------------------------------------------- 32 bits, bools

/** Both known; or which one is: then x is its value, and the other is left. */
enum { NEITHER, BOTH, FIRST, SECOND };
static u32 ask(const struct spirv *s, u32 a, u32 b, u32 *x, u32 *y) {
  const bool p = spv_known(s, a, x), q = spv_known(s, b, y);
  return p && q ? BOTH : p ? FIRST : q ? SECOND : NEITHER;
}
static u32 two(struct spirv *s, u32 op, u32 a, u32 b) {
  const u32 type = spv_type(s, U32_);
  return MAKE(s, op, type, a, b);
}
u32 spv_add(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_u32(s, x + y);
  case FIRST: if (x == 0) return b; break;
  case SECOND: if (y == 0) return a; break;
  }
  return two(s, OpIAdd, a, b);
}
u32 spv_sub(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  const u32 known = ask(s, a, b, &x, &y);
  if (known == BOTH) return spv_u32(s, x - y);
  if (known == SECOND && y == 0) return a;
  return two(s, OpISub, a, b);
}
u32 spv_mul(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_u32(s, x * y);
  case FIRST: if (x <= 1) return x == 0 ? a : b; break;
  case SECOND: if (y <= 1) return y == 0 ? b : a; break;
  }
  return two(s, OpIMul, a, b);
}
void spv_mul_whole(struct spirv *s, u32 a, u32 b, bool sign, u32 half[2]) {
  const u32 type = spv_type(s, U32_), both = ONCE(s, OpTypeStruct, 0, type, type), r = MAKE(s, sign ? OpSMulExtended : OpUMulExtended, both, a, b);
  for (u32 k = 0; k < 2; k++) half[k] = MAKE(s, OpCompositeExtract, type, r, k);
}
u32 spv_and(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_u32(s, x & y);
  case FIRST: if (x == 0 || x == ONES) return x == 0 ? a : b; break;
  case SECOND: if (y == 0 || y == ONES) return y == 0 ? b : a; break;
  }
  return two(s, OpBitwiseAnd, a, b);
}
u32 spv_or(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_u32(s, x | y);
  case FIRST: if (x == 0 || x == ONES) return x == 0 ? b : a; break;
  case SECOND: if (y == 0 || y == ONES) return y == 0 ? a : b; break;
  }
  return two(s, OpBitwiseOr, a, b);
}
u32 spv_xor(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_u32(s, x ^ y);
  case FIRST: if (x == 0) return b; break;
  case SECOND: if (y == 0) return a; break;
  }
  return two(s, OpBitwiseXor, a, b);
}
u32 spv_not(struct spirv *s, u32 a) {
  u32 x;
  const u32 type = spv_type(s, U32_);
  if (spv_known(s, a, &x)) return spv_u32(s, ~x);
  return s->ones != 0 ? MAKE(s, OpBitwiseXor, type, a, s->ones) : MAKE(s, OpNot, type, a);
}
static u32 shift(struct spirv *s, u32 op, u32 a, u32 b) {
  u32 x, y;
  const u32 known = ask(s, a, b, &x, &y);
  if (known == SECOND && y == 0) return a;
  if (known == BOTH && y < 32)
    return spv_u32(s, op == OpShiftLeftLogical ? x << y : op == OpShiftRightLogical ? x >> y : (u32)((i32)x >> y));
  return two(s, op, a, b);
}
u32 spv_shl(struct spirv *s, u32 a, u32 b) { return shift(s, OpShiftLeftLogical, a, b); }
u32 spv_shr(struct spirv *s, u32 a, u32 b) { return shift(s, OpShiftRightLogical, a, b); }
u32 spv_sar(struct spirv *s, u32 a, u32 b) { return shift(s, OpShiftRightArithmetic, a, b); }
u32 spv_compare(struct spirv *s, u32 op, u32 a, u32 b) {
  u32 x, y;
  if (ask(s, a, b, &x, &y) == BOTH) {
    const i32 p = (i32)x, q = (i32)y;
    switch (op) {
    case OpIEqual: return spv_bool(s, x == y);
    case OpINotEqual: return spv_bool(s, x != y);
    case OpUGreaterThan: return spv_bool(s, x > y);
    case OpSGreaterThan: return spv_bool(s, p > q);
    case OpUGreaterThanEqual: return spv_bool(s, x >= y);
    case OpSGreaterThanEqual: return spv_bool(s, p >= q);
    case OpULessThan: return spv_bool(s, x < y);
    case OpSLessThan: return spv_bool(s, p < q);
    case OpULessThanEqual: return spv_bool(s, x <= y);
    case OpSLessThanEqual: return spv_bool(s, p <= q);
    }
  }
  const u32 type = spv_type(s, BOOL_);
  return MAKE(s, op, type, a, b);
}
u32 spv_both(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_bool(s, x && y);
  case FIRST: return x ? b : a;
  case SECOND: return y ? a : b;
  }
  const u32 type = spv_type(s, BOOL_);
  return a == b ? a : MAKE(s, OpLogicalAnd, type, a, b);
}
u32 spv_either(struct spirv *s, u32 a, u32 b) {
  u32 x, y;
  switch (ask(s, a, b, &x, &y)) {
  case BOTH: return spv_bool(s, x || y);
  case FIRST: return x ? a : b;
  case SECOND: return y ? b : a;
  }
  const u32 type = spv_type(s, BOOL_);
  return a == b ? a : MAKE(s, OpLogicalOr, type, a, b);
}
u32 spv_never(struct spirv *s, u32 a) {
  u32 x;
  const u32 type = spv_type(s, BOOL_);
  return spv_known(s, a, &x) ? spv_bool(s, !x) : MAKE(s, OpLogicalNot, type, a);
}
u32 spv_select(struct spirv *s, u32 type, u32 c, u32 a, u32 b) {
  u32 x;
  if (a == b) return a;
  if (spv_known(s, c, &x)) return x ? a : b;
  return MAKE(s, OpSelect, type, c, a, b);
}
u32 spv_glsl1(struct spirv *s, u32 type, enum spv_glsl f, u32 a) { return MAKE(s, OpExtInst, type, s->glsl, f, a); }
u32 spv_glsl2(struct spirv *s, u32 type, enum spv_glsl f, u32 a, u32 b) { return MAKE(s, OpExtInst, type, s->glsl, f, a, b); }

// ----------------------------------------------------------- memory, and flow

u32 spv_load(struct spirv *s, u32 type, u32 variable) { return MAKE(s, OpLoad, type, variable); }
void spv_store(struct spirv *s, u32 variable, u32 value) { DO(s, OpStore, variable, value); }
u32 spv_peek(struct spirv *s, u32 type, u32 address, u32 align) {
  const u32 pointer = spv_pointer(s, InPhysical, type);
  return MAKE(s, OpLoad, type, MAKE(s, OpConvertUToPtr, pointer, address), 2, align);
}
void spv_poke(struct spirv *s, u32 type, u32 address, u32 value, u32 align) {
  const u32 pointer = spv_pointer(s, InPhysical, type);
  DO(s, OpStore, MAKE(s, OpConvertUToPtr, pointer, address), value, 2, align);
}
u32 spv_label(struct spirv *s) { return s->ids++; }
void spv_at(struct spirv *s, u32 label) { DO(s, OpLabel, label); }
void spv_goto(struct spirv *s, u32 label) { DO(s, OpBranch, label); }
void spv_fork(struct spirv *s, u32 c, u32 yes, u32 no, u32 merge) {
  DO(s, OpSelectionMerge, merge, 0);
  DO(s, OpBranchConditional, c, yes, no);
}
u32 spv_if(struct spirv *s, u32 c) {
  const u32 then = spv_label(s), merge = spv_label(s);
  spv_fork(s, c, then, merge, merge);
  spv_at(s, then);
  return merge;
}
void spv_fi(struct spirv *s, u32 merge) {
  spv_goto(s, merge);
  spv_at(s, merge);
}
struct spv_for spv_for(struct spirv *s, u32 count) {
  const u32 type = spv_type(s, U32_);
  struct spv_for f = {.counter = spv_local(s, type), .header = spv_label(s), .more = spv_label(s), .merge = spv_label(s)};
  const u32 test = spv_label(s), body = spv_label(s);
  spv_store(s, f.counter, spv_u32(s, 0));
  spv_goto(s, f.header);
  spv_at(s, f.header);
  // (DontUnroll: there may be hundreds of these, and what's in them is long.)
  DO(s, OpLoopMerge, f.merge, f.more, 2);
  spv_goto(s, test);
  spv_at(s, test);
  f.n = spv_load(s, type, f.counter);
  DO(s, OpBranchConditional, spv_compare(s, OpULessThan, f.n, count), body, f.merge);
  spv_at(s, body);
  return f;
}
void spv_rof(struct spirv *s, const struct spv_for *f) {
  spv_goto(s, f->more);
  spv_at(s, f->more);
  spv_store(s, f->counter, spv_add(s, f->n, spv_u32(s, 1)));
  spv_goto(s, f->header);
  spv_at(s, f->merge);
}
static void change_places(struct spirv *s, enum spv_part with) {
  const struct words w = s->part[BODY];
  s->part[BODY] = s->part[with];
  s->part[with] = w;
}
void spv_at_start(struct spirv *s) { change_places(s, START); }
u32 spv_function(struct spirv *s, u32 type, const u32 *kinds, u32 *given, u32 n) {
  u32 w[8] = {type};
  memcpy(w + 1, kinds, n * 4);
  const u32 kind = spv_once(s, OpTypeFunction, 0, w, 1 + n), id = s->ids++;
  change_places(s, FUNCTIONS);
  DO(s, OpFunction, type, id, 0, kind);
  for (u32 k = 0; k < n; k++) {
    given[k] = s->ids++;
    DO(s, OpFunctionParameter, kinds[k], given[k]);
  }
  spv_at(s, spv_label(s));
  return id;
}
void spv_function_end(struct spirv *s) {
  spv_put(s, BODY, OpFunctionEnd, NULL, 0);
  change_places(s, FUNCTIONS);
}
