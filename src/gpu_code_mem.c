// Messages to memory as SPIR-V: what eu_mem.c does, for UGM and SLM.
//
// A guest's address is looked for in the runtime's table (gpu.h's `where`),
// first for all lanes: if one isn't found the thread stops before anything
// is done. A lane's numbers lie in two pages at the most. What eu_mem.c would
// say something about, the CPU does.
#include "gpu_code.h"

#define T(name) spv_type(s, name)
#define N(v) spv_u32(s, v)
#define L(v) spv_u64(s, v)

/** Operations: eu_mem.c's. */
enum {
  LOAD,
  LOAD_SOME = 2,
  STORE = 4,
  STORE_SOME = 6,
  ADD_ONE = 8,
  SUB_ONE,
  A_LOAD,
  A_STORE,
  A_ADD,
  A_SUB,
  A_MIN,
  A_MAX,
  A_UMIN,
  A_UMAX,
  A_SWAP_IF,
  A_FADD,
  A_FSUB,
  A_FMIN,
  A_FMAX,
  A_FSWAP_IF,
  A_AND,
  A_OR,
  A_XOR,
  FENCE = 31,
};
enum { FLAT, BINDLESS, STATE_AT, SLOT, STATELESS = 255 };
/** Scopes, and what an atomic orders besides itself: nothing. */
enum { DEVICE = 1, WORKGROUP = 2, RELAXED = 0 };

static u32 add64(struct spirv *s, u32 a, u32 b) { return MAKE(s, OpIAdd, T(U64_), a, b); }
static u32 and64(struct spirv *s, u32 a, u64 b) { return MAKE(s, OpBitwiseAnd, T(U64_), a, L(b)); }
static u32 longer(struct spirv *s, u32 v) { return MAKE(s, OpUConvert, T(U64_), v); }
static u32 longer_signed(struct spirv *s, u32 v) { return MAKE(s, OpSConvert, T(U64_), v); }
static u32 shorter(struct spirv *s, u32 v) { return MAKE(s, OpUConvert, T(U32_), v); }
static u32 right64(struct spirv *s, u32 v, u32 by) { return MAKE(s, OpShiftRightLogical, T(U64_), v, N(by)); }
static u32 compare64(struct spirv *s, u32 op, u32 a, u32 b) { return MAKE(s, op, T(BOOL_), a, b); }
static u32 pair(struct spirv *s, u32 low, u32 high) { return MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), low, high)); }
static u32 part(struct spirv *s, u32 v, u32 n) { return MAKE(s, OpCompositeExtract, T(U32_), v, n); }

// ------------------------------------------------------------------- pages

/** What where() gives besides: there's none; it's all of a region in one piece. (Distances are multiples of a page.) */
enum { NONE = 1, WHOLE = 2 };
/**
 * u64 where(u64 va, bool write, u64 table, u32 regions): gpu.h says how it goes. What it gives is how far the GPU's address is from the
 * guest's, with WHOLE or without, or NONE. (A loop, though most are at their first place: it's in every message, and has to be short.)
 */
static u32 where_function(struct gc *g) {
  struct spirv *const s = &g->s;
  if (g->where != 0) return g->where;
  const u32 kinds[4] = {T(U64_), T(BOOL_), T(U64_), T(U32_)};
  u32 given[4], own[4];
  g->where = spv_function(s, T(U64_), kinds, given, 4);
  const u32 va = given[0], write = given[1];
  for (u32 k = 0; k < 4; k++) {
    const u32 pointer = spv_pointer(s, InFunction, T(k == 0 ? U32_ : U64_));
    own[k] = s->ids++;
    PUT(s, BODY, OpVariable, pointer, own[k], InFunction);
  }
  const u32 left = own[0], result = own[1], entry = own[2], at = own[3];
  const u32 region = spv_add(s, spv_and(s, shorter(s, right64(s, va, 21)), N(0x7ffffff)), N(1)), hash = spv_shr(s, spv_mul(s, region, N(0x9e3779b1)), N(12));
  spv_store(s, left, N(GPU_PROBES));
  spv_store(s, result, L(NONE));
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s), next = spv_label(s), there = spv_label(s), on = spv_label(s);
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 2);
  spv_goto(s, body);
  spv_at(s, body);
  const u32 slot = spv_and(s, spv_add(s, hash, spv_sub(s, N(GPU_PROBES), spv_load(s, T(U32_), left))), given[3]);
  const u32 place = add64(s, given[2], longer(s, spv_shl(s, slot, N(5)))), four = spv_peek(s, T(V4_), place, 8), who = part(s, four, 0);
  _Static_assert(sizeof(struct gpu_region) == 1 << 5, "where() counts on it");
  spv_fork(s, spv_compare(s, OpIEqual, who, region), there, next, next);
  spv_at(s, there);
  {
    // Its pages, or all of it in one piece.
    const u32 rest = spv_peek(s, T(V4_), add64(s, place, L(16)), 8), page = spv_and(s, shorter(s, right64(s, va, 12)), N(511));
    const u32 pages = pair(s, part(s, four, 2), part(s, four, 3)), whole = compare64(s, OpIEqual, pages, L(0));
    spv_store(s, entry, pair(s, part(s, rest, 0), part(s, rest, 1)));
    const u32 some = spv_if(s, spv_never(s, whole));
    spv_store(s, entry, spv_peek(s, T(U64_), add64(s, pages, longer(s, spv_shl(s, page, N(3)))), 8));
    spv_fi(s, some);
    const u32 e = spv_load(s, T(U64_), entry), needs = spv_select(s, T(U32_), write, N(GPU_THERE | GPU_WRITES), N(GPU_THERE));
    const u32 good = spv_if(s, spv_compare(s, OpIEqual, spv_and(s, shorter(s, e), needs), needs));
    const u32 writes = spv_if(s, write);
    spv_poke(s, T(U32_), add64(s, pair(s, part(s, rest, 2), part(s, rest, 3)), longer(s, spv_shl(s, page, N(2)))), N(1), 4);
    spv_fi(s, writes);
    // From where its page, or its region, begins to where that is here.
    const u32 begin = spv_select(s, T(U64_), whole, and64(s, va, 0xffffffe00000ull), and64(s, va, 0xfffffffff000ull));
    spv_store(s, at, MAKE(s, OpISub, T(U64_), and64(s, e, ~4095ull), begin));
    spv_store(s, result, MAKE(s, OpBitwiseOr, T(U64_), spv_load(s, T(U64_), at), spv_select(s, T(U64_), whole, L(WHOLE), L(0))));
    spv_fi(s, good);
    spv_goto(s, merge);
  }
  spv_at(s, next);
  const u32 fewer = spv_sub(s, spv_load(s, T(U32_), left), N(1));
  spv_store(s, left, fewer);
  DO(s, OpBranchConditional, spv_both(s, spv_compare(s, OpINotEqual, who, N(0)), spv_compare(s, OpINotEqual, fewer, N(0))), on, merge);
  spv_at(s, on);
  spv_goto(s, more);
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
  DO(s, OpReturnValue, spv_load(s, T(U64_), result));
  spv_function_end(s);
  return g->where;
}
static u32 ask_where(struct gc *g, u32 va, bool write) {
  struct spirv *const s = &g->s;
  const u32 where = where_function(g);
  u32 table = gc_push(g, offsetof(struct gpu_push, table), U64_);
  if (g->apart != 0) table = add64(s, table, g->apart);
  return MAKE(s, OpFunctionCall, T(U64_), where, va, spv_bool(s, write), table, gc_push(g, offsetof(struct gpu_push, regions), U32_));
}
/**
 * What was found last, for reading and for writing: `seen_page` is where it begins, `seen_size` how far it goes (a page, or a region that's in
 * one piece, but for what's written: each page of that has to be marked), `seen_far` the distance.
 */
static void make_seen(struct gc *g) {
  struct spirv *const s = &g->s;
  if (g->seen_page[0] != 0) return;
  for (u32 k = 0; k < 2; k++) {
    // (All addresses are below 2^51, so none is within a page of that.)
    g->seen_page[k] = spv_local_of(s, T(U64_), L(1ull << 63));
    g->seen_far[k] = spv_local_of(s, T(U64_), L(NONE));
  }
  g->seen_size = spv_local_of(s, T(U32_), N(PAGE));
}
/** Whether what was found last isn't all that's needed for `bytes` bytes from an address on: a bool. */
static u32 beyond_seen(struct gc *g, u32 va, u32 bytes, bool write) {
  struct spirv *const s = &g->s;
  make_seen(g);
  // (By halves: a GPU compares 64 bits in three steps, and most have nothing in the upper ones.)
  const u32 on = MAKE(s, OpBitcast, T(V2_), MAKE(s, OpISub, T(U64_), va, spv_load(s, T(U64_), g->seen_page[write])));
  const u32 room = write ? N(PAGE - bytes) : spv_sub(s, spv_load(s, T(U32_), g->seen_size), N(bytes));
  return spv_either(s, spv_compare(s, OpINotEqual, part(s, on, 1), N(0)), spv_compare(s, OpUGreaterThan, part(s, on, 0), room));
}
/**
 * How far the GPU's addresses are from the guest's, for `bytes` bytes from an address on. anew: it's known that beyond_seen(). bad, a variable: it's made GPU_PAGE if some of
 * them aren't there (missing: which; one: it's a number, which is never on two pages), or GPU_ODD if they're on two pages that are apart here: that's rare, as what's large is in one piece.
 */
static u32 distance(struct gc *g, u32 va, u32 bytes, bool one, bool write, bool anew, u32 bad, u32 missing) {
  struct spirv *const s = &g->s;
  make_seen(g);
  const u32 other = anew ? 0 : spv_if(s, beyond_seen(g, va, bytes, write));
  // Once for its first byte, and if that page ends too soon, for the last one.
  const u32 at = spv_local(s, T(U64_)), again = spv_local(s, T(BOOL_));
  spv_store(s, at, va);
  spv_store(s, again, spv_bool(s, false));
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s);
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 2);
  spv_goto(s, body);
  spv_at(s, body);
  const u32 now = spv_load(s, T(U64_), at), found = ask_where(g, now, write), none = spv_label(s), there = spv_label(s);
  spv_fork(s, compare64(s, OpIEqual, found, L(NONE)), none, there, there);
  spv_at(s, none);
  spv_store(s, bad, N(GPU_PAGE));
  spv_store(s, missing, now);
  spv_goto(s, merge);
  spv_at(s, there);
  const u32 far_now = and64(s, found, ~4095ull);
  if (!one) {
    const u32 second = spv_label(s), first = spv_label(s), apart = spv_label(s), odd = spv_label(s);
    spv_fork(s, spv_load(s, T(BOOL_), again), second, first, first);
    spv_at(s, second);
    spv_fork(s, compare64(s, OpINotEqual, far_now, spv_load(s, T(U64_), g->seen_far[write])), odd, apart, apart);
    spv_at(s, odd);
    spv_store(s, bad, N(GPU_ODD));
    spv_goto(s, merge);
    spv_at(s, apart);
    spv_goto(s, merge);
    spv_at(s, first);
  }
  const u32 whole = spv_compare(s, OpINotEqual, spv_and(s, shorter(s, found), N(WHOLE)), N(0));
  spv_store(s, g->seen_far[write], far_now);
  spv_store(s, g->seen_page[write], write ? and64(s, va, ~4095ull) : spv_select(s, T(U64_), whole, and64(s, va, ~0x1fffffull), and64(s, va, ~4095ull)));
  if (!write) spv_store(s, g->seen_size, spv_select(s, T(U32_), whole, N(2 * MIB), N(PAGE)));
  if (one) spv_goto(s, merge);
  else {
    spv_store(s, at, add64(s, va, L(bytes - 1)));
    spv_store(s, again, spv_bool(s, true));
    DO(s, OpBranchConditional, beyond_seen(g, va, bytes, write), more, merge);
  }
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
  if (other != 0) spv_fi(s, other);
  return spv_load(s, T(U64_), g->seen_far[write]);
}
/** Of one number. */
static u32 far(struct gc *g, u32 va, bool write, u32 bad, u32 missing) { return distance(g, va, 1, true, write, false, bad, missing); }

// ---------------------------------------------------------------- messages

/** A message, taken apart: eu_memory()'s beginning. */
struct sending {
  u32 op, how;
  bool shared, write, atomic, some, turned;
  /** Bytes in memory and in registers; the kind of number; which numbers of a vector, how many, and the first and last of them. */
  u32 size, room, kind, mask, many, first, last;
  /** Bytes of an address; of registers from one number of a lane to the next. */
  u32 address, step;
  u32 lanes, from, more, to;
  /** Numbers an atomic is given. */
  u32 given;
  /** What's added to each address, if that's known, or the register word it's in. */
  i32 add;
  u32 add_from;
};
static i32 signed_bits(u32 v, u32 bits) { return (i32)(v << (32 - bits)) >> (32 - bits); }
static const char *take_apart(const struct inst *i, struct sending *m) {
  const u32 d = i->descriptor;
  *m = (struct sending){.op = d & 63, .how = d >> 29 & 3, .shared = i->function == TO_SLM, .lanes = i->lanes};
  if (i->function != TO_UGM && i->function != TO_SLM) return "a message to that unit isn't translated";
  if (i->descriptor_in_a0) return "a message whose descriptor is in a0 isn't translated";
  if (i->ends) return "a last message that's to memory isn't translated";
  if (i->extended_in_a0 && !i->bindless) return "a message to shared memory by a0 isn't translated";
  if (m->op == FENCE) return NULL;
  if (m->op != LOAD && m->op != LOAD_SOME && m->op != STORE && m->op != STORE_SOME && (m->op < ADD_ONE || m->op > A_XOR)) return "blocks of rows aren't translated";
  if (m->shared && m->how != FLAT) return "shared memory with a surface";
  m->write = m->op == STORE || m->op == STORE_SOME;
  m->some = m->op == LOAD_SOME || m->op == STORE_SOME;
  m->atomic = m->op >= ADD_ONE;
  static const u8 IN_MEMORY[8] = {1, 2, 4, 8, 1, 2, 2, 0}, IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0};
  static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
  m->kind = d >> 9 & 7;
  m->size = IN_MEMORY[m->kind];
  m->room = IN_REGISTERS[m->kind];
  const u32 wide = d >> 7 & 3;
  if (m->size == 0 || wide == 0) return "a message with numbers or addresses there aren't";
  m->address = 1u << wide;
  m->turned = !m->some && (d >> 15 & 1);
  m->many = m->some ? (u32)__builtin_popcount(d >> 12 & 15) : NUMBERS[d >> 12 & 7];
  m->mask = m->some ? d >> 12 & 15 : 0;
  if (m->turned && (m->lanes != 1 || m->size < 4)) return "a block that isn't one";
  if (!m->turned && m->many > 8) return "a vector of more than 8 numbers";
  if (m->many == 0) return "a message for no numbers";
  m->first = m->some ? (u32)__builtin_ctz(m->mask) : 0;
  m->last = m->some ? 31 - (u32)__builtin_clz(m->mask) : m->many - 1;
  if (m->atomic && (m->size < 4 || m->many != 1)) return "atomics of less than 32 bits aren't translated";

  const u32 grfs0 = d >> 25 & 15, back = d >> 20 & 31, grfs1 = i->second_length;
  m->from = i->src[0].nr * 64u;
  m->more = i->src[1].nr * 64u;
  m->to = i->dst.file == GRF && back != 0 ? i->dst.nr * 64u : GC_NONE;
  // How they lie: as eu_memory() has it.
  u32 slots = m->lanes > 16 ? 32 : 16, addresses, total, needs;
  for (;; slots = 8) {
    m->step = m->turned ? 0 : (slots * m->room + 63) / 64 * 64;
    addresses = m->turned ? 1 : (slots * m->address + 63) / 64;
    total = m->turned ? (m->many * m->room + 63) / 64 : m->many * m->step / 64;
    m->given = !m->atomic ? 0 : m->op == A_SWAP_IF || m->op == A_FSWAP_IF ? 2 : m->op == ADD_ONE || m->op == SUB_ONE || m->op == A_LOAD ? 0 : 1;
    needs = m->atomic ? m->given * m->step / 64 : m->write ? total : 0;
    if (m->lanes > 8 || m->turned || slots == 8) break;
    if (grfs0 >= addresses && grfs1 >= needs && (m->write || m->to == GC_NONE || back >= total)) break;
  }
  if (grfs0 < addresses || grfs1 < needs || (!m->write && m->to != GC_NONE && back < total)) return "a message with fewer registers than it needs";
  if (m->how == FLAT) {
    // (The sum of 32 bits, whatever the sign.)
    m->add = signed_bits(i->extended >> 12, 20);
    if (i->extended_in_a0) m->add_from = (ARF0 + ADDRESS + i->extended_from) / 4;
  } else if (m->how == SLOT) {
    if (i->extended_in_a0) return "a message to a slot that a0 has isn't translated";
    m->add = i->extended >> 24 == STATELESS ? 0 : signed_bits(i->extended >> 12 & 4095, 12);
  } else m->add = signed_bits((i->extra >> 19) << 4 | (i->extra >> 12 & 15), 17);
  return NULL;
}
const char *gc_send_cannot(const struct gc *g, const struct inst *i, u32 ip) {
  if (i->function == TO_SAMPLER && gc_samples(g, i, ip)) return NULL;
  if (i->ends && i->function == TO_GATEWAY && i->no_mask && i->predicate == P_NONE) return NULL;
  struct sending m;
  if (i->function == TO_GATEWAY && !i->ends && !i->descriptor_in_a0 && (i->descriptor & 7) == 4 && i->predicate == P_NONE && i->no_mask && g->a->group != 0 && g->a->barriers)
    return NULL;
  if ((i->function == TO_TGM || i->function == TO_URB) && !i->descriptor_in_a0 && (i->descriptor & 63) == FENCE) return NULL;
  const char *const why = take_apart(i, &m);
  if (why != NULL || m.op == FENCE) return why;
  if (m.atomic && m.size == 8 && (m.shared ? !g->a->can->shared_atomics64 : !g->a->can->atomics64)) return "the device has no such atomics of 64 bits";
  if (m.atomic && m.size == 8 && m.shared) return "atomics of 64 bits in shared memory aren't translated";
  if (m.shared && (g->a->slm < 4 || g->a->slm > g->a->can->shared)) return "the device has less shared memory";
  return NULL;
}

/** While it's made: variables for what's wrong with it, and a buffer's place. */
struct sends {
  struct gc *g;
  struct spirv *s;
  const struct inst *i;
  struct sending m;
  /** enum gpu_why, or ONES: nothing; and the address that isn't there. */
  u32 bad, missing;
  /** A u32: 1 if what isn't there is to be written to. */
  u32 more;
  /** Of a buffer: where it is and how large, both u64. 0: it's flat, or shared memory. */
  u32 base, size;
  /** The same size, but ONES if it's more than 32 bits can say; and a lane's place in the buffer, if that's one of 32 bits: or 0. */
  u32 size32, narrow;
};

/** if (nothing's wrong so far) { ... } */
static u32 if_good(struct spirv *s, u32 bad) { return spv_if(s, spv_compare(s, OpIEqual, spv_load(s, T(U32_), bad), N(ONES))); }
/** What a0 has at a message, if an instruction not far before it says so. */
static bool known_a0(const struct gc *g, const struct gc_step *step, u32 from, u32 *v) {
  const struct gc_step *const first = gc_first_of_block(g, step);
  for (const struct gc_step *p = step; p > first;) {
    const struct inst *const i = &(--p)->i;
    if (i->form == FORM_SEND || i->form == FORM_NOP || i->form == FORM_DPAS || i->op == OP_SYNC) continue;
    if (i->dst.indirect) return false;
    u16 at[256];
    const u32 many = eu_bytes(g->who, i, &i->dst, false, ONES, at);
    bool mine = false;
    for (u32 n = 0; n < many; n++) mine |= at[n] >= ARF0 + ADDRESS + from && at[n] < ARF0 + ADDRESS + from + 4;
    if (!mine) continue;
    *v = (u32)i->src[0].imm;
    return i->op == OP_MOV && i->lanes == 1 && i->no_mask && i->predicate == P_NONE && !i->saturate && i->src[0].file == IMM && (i->src[0].type == UD || i->src[0].type == D) &&
           (i->dst.type == UD || i->dst.type == D) && i->dst.sub == from;
  }
  return false;
}
/** Whether a message goes to a buffer that a state describes, and by which number: of a slot, or how far on the state is. `known`: it's *v. */
static bool names_buffer(const struct gc *g, const struct gc_step *step, const struct sending *m, bool *known, u32 *v) {
  const struct inst *const i = &step->i;
  if (m->shared || m->how == FLAT || (m->how == SLOT && i->extended >> 24 == STATELESS)) return false;
  *known = true;
  if (m->how == SLOT) *v = i->extended >> 24;
  else if (!i->extended_in_a0) *v = i->extended & ~63u;
  else *known = known_a0(g, step, i->extended_from, v), *v &= ~63u;
  return true;
}
static struct gc_buffer *buffer_named(struct gc *g, u32 how, bool known, u32 which) {
  for (u32 n = 0; n < g->buffers_n; n++) {
    struct gc_buffer *const v = &g->buffers[n];
    if (v->how == how && v->known == known && (!known || v->which == which)) return v;
  }
  return NULL;
}
static struct gc_buffer *new_buffer(struct gc *g, u32 how, bool known, u32 which) {
  struct spirv *const s = &g->s;
  struct gc_buffer *const v = &g->buffers[g->buffers_n++];
  *v = (struct gc_buffer){.how = how, .known = known, .which = which};
  v->bad = spv_local_of(s, T(U32_), N(ONES));
  v->base = spv_local_of(s, T(U64_), L(0));
  v->size = spv_local_of(s, T(U64_), L(0));
  v->size32 = spv_local_of(s, T(U32_), N(0));
  // (No slot and no state has that number.)
  if (!known) v->last = spv_local_of(s, T(U32_), N(ONES));
  return v;
}
/** Where a buffer is that a state describes: read_place(). If there's something wrong `bad` says what, and `base` which address isn't there. */
static void read_state(struct gc *g, const struct gc_buffer *v, u32 which) {
  struct spirv *const s = &g->s;
  u32 slots = 0;
  spv_store(s, v->bad, N(ONES));
  if (v->how == SLOT) {
    const u32 at = add64(s, gc_push(g, offsetof(struct gpu_push, binding_table), U64_), longer(s, spv_shl(s, which, N(2)))), here = add64(s, at, far(g, at, false, v->bad, v->base));
    slots = if_good(s, v->bad);
    which = spv_and(s, spv_peek(s, T(U32_), here, 4), N(~63u));
  }
  const u32 state = add64(s, gc_push(g, v->how == BINDLESS ? offsetof(struct gpu_push, bindless) : offsetof(struct gpu_push, surfaces), U64_), longer(s, which));
  const u32 here = add64(s, state, far(g, state, false, v->bad, v->base)), good = if_good(s, v->bad);
  const u32 w0 = spv_peek(s, T(V4_), here, 16), w8 = spv_peek(s, T(V2_), add64(s, here, L(32)), 8);
  const u32 type = spv_shr(s, part(s, w0, 0), N(29)), w2 = part(s, w0, 2), w3 = part(s, w0, 3);
  const u32 pitch = spv_add(s, spv_and(s, w3, N(0x3ffff)), N(1));
  const u32 base = and64(s, MAKE(s, OpBitcast, T(U64_), w8), 0xffffffffffffull);
  const u32 last = spv_or(s, spv_or(s, spv_and(s, w2, N(0x7f)), spv_shl(s, spv_and(s, spv_shr(s, w2, N(16)), N(0x3fff)), N(7))), spv_shl(s, spv_shr(s, w3, N(21)), N(21)));
  const u32 scratch = spv_compare(s, OpIEqual, type, N(6)), buffer = spv_compare(s, OpIEqual, type, N(4));
  u32 before[2], all[2];
  spv_mul_whole(s, spv_load(s, T(U32_), g->number), pitch, false, before);
  spv_mul_whole(s, last, pitch, false, all);
  const u32 mine = add64(s, base, pair(s, before[0], before[1])), room = longer(s, pitch), size = add64(s, pair(s, all[0], all[1]), room);
  spv_store(s, v->base, spv_select(s, T(U64_), scratch, mine, base));
  const u32 bytes = spv_select(s, T(U64_), scratch, room, spv_select(s, T(U64_), buffer, size, L(0))), halves = MAKE(s, OpBitcast, T(V2_), bytes);
  spv_store(s, v->size, bytes);
  spv_store(s, v->size32, spv_select(s, T(U32_), spv_compare(s, OpIEqual, part(s, halves, 1), N(0)), part(s, halves, 0), N(ONES)));
  // (7 is none. Others aren't buffers, which is to be said.)
  // (And if it's how scratch memory is written to, it has to be that: who has written elsewhere can't begin anew.)
  const u32 known = spv_either(s, v->how == STATE_AT && g->saves ? scratch : spv_either(s, scratch, buffer), spv_compare(s, OpIEqual, type, N(7)));
  spv_store(s, v->bad, spv_select(s, T(U32_), known, N(ONES), N(GPU_ODD)));
  spv_fi(s, good);
  if (slots != 0) spv_fi(s, slots);
}
/** As a thread begins: all buffers the program has by a number that's known are looked for. If one isn't there only who needs it minds. */
void gc_buffers(struct gc *g) {
  for (u32 n = 0; n < g->blocks_n; n++) {
    const struct gc_block *const b = &g->blocks[n];
    for (u32 k = 0; k < b->done && b->reached; k++) {
      const struct gc_step *const step = &g->steps[b->first + k];
      struct sending m;
      bool known;
      u32 which;
      if (step->stops != NULL || step->i.form != FORM_SEND || (step->i.descriptor & 63) == FENCE || take_apart(&step->i, &m) != NULL) continue;
      if (!names_buffer(g, step, &m, &known, &which) || !known || buffer_named(g, m.how, true, which) != NULL) continue;
      // (The last ones are for those with no place of their own.)
      if (g->buffers_n >= COUNT(g->buffers) - 4) return;
      read_state(g, new_buffer(g, m.how, true, which), spv_u32(&g->s, which));
    }
  }
}
/** A message's: x->base and x->size. If something's wrong with its state x->bad says so, and they're anything. */
static void find_buffer(struct sends *x, const struct gc_step *step, bool known, u32 which) {
  struct gc *const g = x->g;
  struct spirv *const s = x->s;
  struct gc_buffer *v = known ? buffer_named(g, x->m.how, true, which) : NULL;
  if (v == NULL) {
    v = buffer_named(g, x->m.how, false, 0);
    if (v == NULL) v = new_buffer(g, x->m.how, false, 0);
    const u32 now = known ? N(which) : spv_and(s, gc_get(g, (ARF0 + ADDRESS + step->i.extended_from) / 4), N(~63u));
    const u32 other = spv_if(s, spv_compare(s, OpINotEqual, now, spv_load(s, T(U32_), v->last)));
    read_state(g, v, now);
    spv_store(s, v->last, now);
    spv_fi(s, other);
  }
  const u32 bad = spv_load(s, T(U32_), v->bad);
  spv_store(s, x->bad, bad);
  x->base = spv_load(s, T(U64_), v->base);
  x->size = spv_load(s, T(U64_), v->size);
  x->size32 = spv_load(s, T(U32_), v->size32);
  spv_store(s, x->missing, x->base);
  if (x->more != 0) x->more = spv_select(s, T(U32_), spv_compare(s, OpIEqual, bad, N(ONES)), x->more, N(0));
}

/** A lane's address, as eu_memory()'s `places`: a u64. */
static u32 address_of(struct sends *x, u32 raw) {
  struct gc *const g = x->g;
  struct spirv *const s = x->s;
  const struct sending *const m = &x->m;
  const bool flat = x->base == 0;
  const bool general = m->how == SLOT && flat;
  u32 at;
  if (m->address == 8) {
    u32 add = 0;
    if (m->add_from != 0) add = longer_signed(s, spv_sar(s, gc_get(g, m->add_from), N(12)));
    else if (m->add != 0) add = L((u64)(i64)m->add);
    at = add == 0 ? raw : add64(s, raw, add);
  } else if (flat || m->address == 4) {
    // (Of a buffer it's a sum of 32 bits as well.)
    const u32 add = m->add_from != 0 ? spv_sar(s, gc_get(g, m->add_from), N(12)) : N((u32)m->add);
    at = spv_add(s, raw, add);
    if (m->shared) return spv_and(s, at, N(0xffffff));
    x->narrow = at;
    at = longer(s, at);
  } else at = add64(s, longer(s, raw), L((u64)(i64)m->add));
  if (m->shared) return spv_and(s, shorter(s, at), N(0xffffff));
  if (general) at = add64(s, at, gc_push(g, offsetof(struct gpu_push, general), U64_));
  // (Most are proper ones; the others aren't in the table, as it has none so high.)
  return flat && m->address == 8 ? and64(s, at, 0xffffffffffffull) : at;
}

/** What a lane's numbers are found by: how far they are here from the guest's addresses, on the first page and on the last. */
struct found {
  u32 at, near, end, crosses;
};
/** Looks for them. runs: whether the lane does. */
static struct found look(struct sends *x, u32 at) {
  struct gc *const g = x->g;
  struct spirv *const s = x->s;
  const struct sending *const m = &x->m;
  struct found f = {.at = at};
  const u32 first = m->first == 0 ? at : add64(s, at, L(m->first * m->size));
  f.near = far(g, first, m->write || (m->atomic && m->op != A_LOAD), x->bad, x->missing);
  if (m->first == m->last) return f;
  // (Seldom, but often enough for lanes by the dozen.)
  f.crosses = spv_compare(s, OpUGreaterThan, spv_add(s, spv_and(s, shorter(s, first), N(4095)), N((m->last - m->first) * m->size)), N(4095));
  const u32 end = spv_local(s, T(U64_));
  spv_store(s, end, f.near);
  const u32 more = spv_if(s, f.crosses);
  u32 last = add64(s, at, L(m->last * m->size));
  // (Beyond a buffer's end nothing has to be there.)
  if (x->base != 0) {
    const u32 most = MAKE(s, OpISub, T(U64_), add64(s, x->base, x->size), L(1));
    last = spv_select(s, T(U64_), compare64(s, OpULessThan, last, most), last, most);
  }
  spv_store(s, end, far(g, last, m->write, x->bad, x->missing));
  spv_fi(s, more);
  f.end = spv_load(s, T(U64_), end);
  return f;
}
/** The GPU's address of what's at one of the guest's, which the message has. */
static u32 place_at(struct sends *x, const struct found *f, u32 va) {
  struct spirv *const s = x->s;
  if (f->crosses == 0) return add64(s, va, f->near);
  // Which page: that of the first number, or the next.
  const u32 first = x->m.first == 0 ? f->at : add64(s, f->at, L(x->m.first * x->m.size));
  const u32 same = compare64(s, OpIEqual, right64(s, va, 12), right64(s, first, 12));
  return add64(s, va, spv_select(s, T(U64_), same, f->near, f->end));
}
/** And of its n-th number. */
static u32 place_of(struct sends *x, const struct found *f, u32 n) { return place_at(x, f, n == 0 ? f->at : add64(x->s, f->at, spv_u64(x->s, n * x->m.size))); }

/** Of a buffer: whether a number's within. */
static u32 within(struct sends *x, u32 at, u32 n) {
  struct spirv *const s = x->s;
  return compare64(s, OpULessThanEqual, add64(s, at, L((n + 1) * x->m.size)), x->size);
}

static u32 shared_word(struct gc *g, u32 word) {
  struct spirv *const s = &g->s;
  if (g->slm == 0) g->slm = spv_global(s, InWorkgroup, spv_array(s, T(U32_), (g->a->slm + 3) / 4, 0));
  const u32 pointer = spv_pointer(s, InWorkgroup, T(U32_));
  return MAKE(s, OpAccessChain, pointer, g->slm, word);
}
u32 gc_shared(struct gc *g, u32 word) { return shared_word(g, word); }

/** A number from memory, as it's in registers then: a u32 or a u64. */
static u32 load(struct sends *x, u32 where) {
  struct spirv *const s = x->s;
  const struct sending *const m = &x->m;
  if (m->shared) {
    const u32 word = spv_load(s, T(U32_), shared_word(x->g, spv_shr(s, where, N(2))));
    if (m->size == 8) return pair(s, word, spv_load(s, T(U32_), shared_word(x->g, spv_add(s, spv_shr(s, where, N(2)), N(1)))));
    if (m->size == 4) return word;
    const u32 v = spv_and(s, spv_shr(s, word, spv_shl(s, spv_and(s, where, N(3)), N(3))), N(BIT(8 * m->size) - 1));
    return m->kind == 6 ? spv_shl(s, v, N(16)) : v;
  }
  if (m->size == 8) return spv_peek(s, T(U64_), where, 8);
  if (m->size == 4) return spv_peek(s, T(U32_), where, 4);
  spv_capability(s, m->size == 2 ? CanStorage16 : CanStorage8);
  const u32 v = MAKE(s, OpUConvert, T(U32_), spv_peek(s, T(m->size == 2 ? U16_ : U8_), where, m->size));
  return m->kind == 6 ? spv_shl(s, v, N(16)) : v;
}
static void store(struct sends *x, u32 where, u32 v) {
  struct spirv *const s = x->s;
  const struct sending *const m = &x->m;
  if (m->kind == 6) v = spv_shr(s, v, N(16));
  if (m->shared) {
    const u32 word = shared_word(x->g, spv_shr(s, where, N(2)));
    if (m->size == 8) {
      const u32 two = MAKE(s, OpBitcast, T(V2_), v);
      spv_store(s, word, part(s, two, 0));
      spv_store(s, shared_word(x->g, spv_add(s, spv_shr(s, where, N(2)), N(1))), part(s, two, 1));
    } else if (m->size == 4) spv_store(s, word, v);
    else {
      // (Its neighbours may be somebody else's.)
      const u32 up = spv_shl(s, spv_and(s, where, N(3)), N(3)), ones = N(BIT(8 * m->size) - 1);
      MAKE(s, OpAtomicAnd, T(U32_), word, N(WORKGROUP), N(RELAXED), spv_not(s, spv_shl(s, ones, up)));
      MAKE(s, OpAtomicOr, T(U32_), word, N(WORKGROUP), N(RELAXED), spv_shl(s, spv_and(s, v, ones), up));
    }
    return;
  }
  if (m->size == 8) spv_poke(s, T(U64_), where, v, 8);
  else if (m->size == 4) spv_poke(s, T(U32_), where, v, 4);
  else {
    spv_capability(s, m->size == 2 ? CanStorage16 : CanStorage8);
    spv_poke(s, T(m->size == 2 ? U16_ : U8_), where, MAKE(s, OpUConvert, T(m->size == 2 ? U16_ : U8_), v), m->size);
  }
}
/** Two floats by their bits, as the module may have denormals count as 0, and here they don't: whether one's less, or the same, or none. */
static u32 is_none(struct spirv *s, u32 v) { return spv_compare(s, OpUGreaterThan, spv_and(s, v, N(0x7fffffff)), N(0x7f800000)); }
static u32 in_order(struct spirv *s, u32 v) {
  // (As integers with a sign they go up as the floats do, once the negative ones are turned around; -0 is 0.)
  const u32 size = spv_and(s, v, N(0x7fffffff));
  return spv_select(s, T(U32_), spv_compare(s, OpSLessThan, v, N(0)), spv_sub(s, N(0), size), size);
}
static u32 changed(struct sends *x, u32 was, u32 a, u32 b) {
  struct spirv *const s = x->s;
  const u32 op = x->m.op;
  if (op == A_FADD || op == A_FSUB) {
    const u32 f = MAKE(s, OpBitcast, T(F32_), was), v = MAKE(s, OpBitcast, T(F32_), a), r = MAKE(s, op == A_FADD ? OpFAdd : OpFSub, T(F32_), f, v);
    PUT(s, MARKS, OpDecorate, r, MarkNoContraction);
    return MAKE(s, OpBitcast, T(U32_), r);
  }
  const u32 p = in_order(s, was), q = in_order(s, a), none = spv_either(s, is_none(s, was), is_none(s, a));
  if (op == A_FSWAP_IF) return spv_select(s, T(U32_), spv_both(s, spv_never(s, none), spv_compare(s, OpIEqual, p, q)), b, was);
  // The number, if the other's none.
  const u32 stays = spv_both(s, spv_never(s, none), spv_compare(s, op == A_FMIN ? OpSLessThan : OpSGreaterThan, p, q));
  return spv_select(s, T(U32_), spv_either(s, stays, is_none(s, a)), was, a);
}
/** One: what was there comes back. */
static u32 atomic(struct sends *x, u32 where, u32 a, u32 b) {
  struct spirv *const s = x->s;
  const struct sending *const m = &x->m;
  const bool large = m->size == 8;
  const u32 type = T(large ? U64_ : U32_), scope = N(m->shared ? WORKGROUP : DEVICE), order = N(RELAXED);
  u32 at;
  if (m->shared) at = shared_word(x->g, spv_shr(s, where, N(2)));
  else {
    const u32 pointer = spv_pointer(s, InPhysical, type);
    at = MAKE(s, OpConvertUToPtr, pointer, where);
  }
  if (large) spv_capability(s, CanInt64Atomics);
  static const u8 OPS[] = {[A_ADD] = OpAtomicIAdd, [A_SUB] = OpAtomicISub, [A_MIN] = OpAtomicSMin, [A_MAX] = OpAtomicSMax, [A_UMIN] = OpAtomicUMin,
                           [A_UMAX] = OpAtomicUMax, [A_AND] = OpAtomicAnd, [A_OR] = OpAtomicOr, [A_XOR] = OpAtomicXor, [A_STORE] = OpAtomicExchange};
  const u32 one = large ? L(1) : N(1);
  switch (m->op) {
  case A_LOAD: return MAKE(s, OpAtomicLoad, type, at, scope, order);
  case ADD_ONE: return MAKE(s, OpAtomicIAdd, type, at, scope, order, one);
  case SUB_ONE: return MAKE(s, OpAtomicISub, type, at, scope, order, one);
  case A_SWAP_IF: return MAKE(s, OpAtomicCompareExchange, type, at, scope, order, order, b, a);
  default: break;
  }
  if (m->op < A_FADD || m->op > A_FSWAP_IF) return MAKE(s, OPS[m->op], type, at, scope, order, a);
  if ((m->op == A_FADD || m->op == A_FSUB) && x->g->a->can->float_add && !m->shared) {
    spv_capability(s, CanAtomicFloatAdd);
    spv_extension(s, "SPV_EXT_shader_atomic_float_add");
    const u32 v = MAKE(s, OpBitcast, T(F32_), m->op == A_FSUB ? spv_xor(s, a, N(0x80000000)) : a), pointer = spv_pointer(s, InPhysical, T(F32_));
    return MAKE(s, OpBitcast, T(U32_), MAKE(s, OpAtomicFAddEXT, T(F32_), MAKE(s, OpConvertUToPtr, pointer, where), scope, order, v));
  }
  // Of floats: until nobody comes between.
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s), seen = spv_local(s, type);
  spv_store(s, seen, MAKE(s, OpAtomicLoad, type, at, scope, order));
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 0);
  spv_goto(s, body);
  spv_at(s, body);
  const u32 was = spv_load(s, type, seen);
  const u32 now = MAKE(s, OpAtomicCompareExchange, type, at, scope, order, order, changed(x, was, a, b), was);
  spv_store(s, seen, now);
  DO(s, OpBranchConditional, spv_compare(s, OpIEqual, now, was), merge, more);
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
  return was;
}

/** Stops the thread if something was wrong for any lane. */
static void stop_if_bad(struct sends *x, const struct gc_block *b, u32 k) {
  struct spirv *const s = x->s;
  const u32 bad = spv_load(s, T(U32_), x->bad);
  gc_stop_if_told(x->g, spv_compare(s, OpINotEqual, bad, N(ONES)), b, k, bad, spv_load(s, T(U64_), x->missing), x->more);
}

/** One of an array's: a variable's part. */
static u32 element(struct spirv *s, u32 array, u32 type, u32 n) {
  const u32 pointer = spv_pointer(s, InFunction, type);
  return MAKE(s, OpAccessChain, pointer, array, n);
}
static u32 array_of(struct gc *g, u32 *array, enum spv_type type, u32 n) {
  struct spirv *const s = &g->s;
  if (*array == 0) *array = spv_local(s, spv_array(s, T(type), n, 0));
  return *array;
}

static void fence(struct gc *g) {
  struct spirv *const s = &g->s;
  // (AcquireRelease; of buffers and shared memory.)
  DO(s, OpMemoryBarrier, N(DEVICE), N(8 | 0x40 | 0x100));
}

/** Whoever has something wrong: the first of the lanes that do says what. */
void gc_stop_if_any(struct gc *g, u32 bad, u32 missing, u32 more, const struct gc_block *b, u32 k) {
  struct spirv *const s = &g->s;
  if (g->trying) return;
  const u32 is = spv_compare(s, OpINotEqual, spv_load(s, T(U32_), bad), N(ONES)), any = spv_if(s, gl_any(g, is)), who = gl_who(g, is);
  const u32 why = gl_of_lane(g, T(U32_), spv_load(s, T(U32_), bad), who), two = MAKE(s, OpBitcast, T(V2_), spv_load(s, T(U64_), missing));
  const u32 where = pair(s, gl_of_lane(g, T(U32_), part(s, two, 0), who), gl_of_lane(g, T(U32_), part(s, two, 1), who));
  gc_stop_if_told(g, spv_bool(s, true), b, k, why, where, more);
  spv_fi(s, any);
}
/** Where lanes' numbers are in registers: `each` bytes on from one to the next. */
static void in_registers(const struct gc *g, const struct inst *i, u32 from, u32 each, i32 *at) {
  for (u32 n = 0; n < LANES; n++) at[n] = n >= i->first && n < (u32)i->first + i->lanes && n < g->a->lanes ? (i32)(from + (n - i->first) * each) : -1;
}
/** Of a block of numbers side by side: lane n's of row r. */
static void in_row(const struct gc *g, u32 from, u32 r, u32 words, i32 *at) {
  const u32 lanes = g->a->lanes;
  for (u32 n = 0; n < LANES; n++) at[n] = n < lanes && r * lanes + n < words ? (i32)(from + 4 * (r * lanes + n)) : -1;
}
/**
 * If an invocation is a lane: each has its own address and numbers (gpu_code_lane.c has them for it), or it's a message of one lane's, which
 * lane 0 sends for all; but of a block of numbers side by side each lane has one of every so many. What's asked of registers, and of other
 * lanes, is asked by all of them, outside of what only some do.
 */
static void send_by_lane(struct sends *x, const struct gc_step *step, const struct gc_block *b, u32 k) {
  struct gc *const g = x->g;
  struct spirv *const s = x->s;
  const struct inst *const i = x->i;
  const struct sending *const m = &x->m;
  const u32 U = T(U32_), all = g->a->lanes, each = m->room == 8 ? 2 : 1, room = m->room < 4 ? m->room : 4;
  const u32 given = m->atomic ? m->given : m->write ? m->many : 0, back = m->write || m->to == GC_NONE ? 0 : m->many;
  bool known = false;
  u32 which = 0;
  const bool one = m->lanes == 1, row = one && m->turned && m->many * each > 1, buffer = names_buffer(g, step, m, &known, &which);
  const u32 words = m->many * each, rows = row ? (words + all - 1) / all : 0;
  if (i->first + m->lanes > all) {
    gc_fail(g, "a message of more lanes than the thread has");
    return;
  }
  // Which lanes: their own bits of what runs, or whether the one does.
  const u32 active = one ? 0 : gl_runs(g, i), predicate = one ? 0 : gl_predicate(g, i);
  const u32 whole = !one || (i->no_mask && i->predicate == P_NONE) ? 0 : spv_compare(s, OpINotEqual, gc_mask(g, i), N(0));
  u32 mine = one ? row ? spv_bool(s, true) : gl_first(g) : gl_among(g, (u32)(((1ull << m->lanes) - 1) << i->first));
  if (active != 0) mine = spv_both(s, mine, active);
  if (predicate != 0) mine = spv_both(s, mine, predicate);
  if (whole != 0) mine = spv_both(s, mine, whole);
  // And of what comes back what's kept of those that don't.
  u32 kept = whole;
  if (!one) {
    const u32 idle = step->idle_kept ? active : 0, off = step->off_kept ? predicate : 0;
    kept = idle != 0 && off != 0 ? spv_both(s, idle, off) : idle | off;
  }

  i32 at[LANES];
  u32 raw, values[16][2] = {{0}};
  if (one) raw = gc_bits(g, (i32)m->from, m->address);
  else {
    in_registers(g, i, m->from, m->address, at);
    raw = gl_read(g, at, m->address);
  }
  for (u32 q = 0; q < given && !row; q++)
    for (u32 h = 0; h < each; h++) {
      const u32 reg = m->more + (m->turned ? q * m->room : q * m->step) + 4 * h;
      if (one) values[q][h] = gc_bits(g, (i32)reg, room);
      else {
        in_registers(g, i, reg, m->room, at);
        values[q][h] = gl_read(g, at, room);
      }
    }
  for (u32 r = 0; r < rows && given != 0; r++) {
    in_row(g, m->more, r, words, at);
    values[r][0] = gl_read(g, at, 4);
  }

  x->bad = spv_local_of(s, U, N(ONES));
  spv_store(s, x->bad, N(ONES));
  if (g->missing == 0) g->missing = spv_local_of(s, T(U64_), L(0));
  x->missing = g->missing;
  x->more = N(m->write || (m->atomic && m->op != A_LOAD));
  if (buffer) find_buffer(x, step, known, which);

  // What comes back: of whoever does nothing it's anything.
  const u32 results = row ? rows : back;
  u32 got[16][2] = {{0}};
  for (u32 q = 0; q < results && back != 0; q++)
    for (u32 h = 0; h < (row ? 1 : each); h++) {
      got[q][h] = spv_local(s, U);
      spv_store(s, got[q][h], spv_undef(s, U));
    }

  // First all lanes' pages are looked for; what's read is read at once, the rest once everybody has theirs.
  const bool twice = m->write || m->atomic, vector = m->first != m->last;
  const u32 kind = m->shared ? U : T(U64_), at_there = twice ? spv_local(s, kind) : 0;
  const u32 goes = spv_local(s, T(BOOL_));
  spv_store(s, goes, spv_bool(s, false));
  for (u32 pass = 0; pass < (twice ? 2 : 1); pass++) {
    const u32 does = spv_if(s, pass == 0 ? mine : spv_load(s, T(BOOL_), goes));
    u32 place, good = 0, going = 0;
    if (pass == 0) {
      if (buffer) good = if_good(s, x->bad);
      place = address_of(x, raw);
      const u32 bytes = (m->last - m->first + 1) * m->size, whole_part = (m->last + 1) * m->size, begins = m->first * m->size;
      const bool all_or_none = m->turned && m->write, changes = m->write || (m->atomic && m->op != A_LOAD);
      const u32 crooked = m->size == 1 ? spv_bool(s, false) : spv_compare(s, OpINotEqual, spv_and(s, m->shared ? place : shorter(s, place), N(m->size - 1)), N(0));
      // Mostly all's well: it's at a multiple, within its buffer, and on the page (or region) that was found last. Only else it's looked closely.
      spv_store(s, goes, spv_bool(s, true));
      if (m->shared) {
        const u32 last = spv_add(s, place, N(whole_part)), odd = spv_if(s, spv_either(s, crooked, spv_compare(s, OpUGreaterThan, last, N(g->a->slm))));
        spv_store(s, x->bad, N(GPU_ODD));
        spv_store(s, goes, spv_bool(s, false));
        spv_fi(s, odd);
      } else {
        const u32 offset = place, narrow = buffer ? x->narrow : 0;
        u32 outside = 0;
        if (narrow != 0) outside = spv_either(s, spv_compare(s, OpUGreaterThanEqual, narrow, x->size32), spv_compare(s, OpULessThan, spv_sub(s, x->size32, narrow), N(whole_part)));
        else if (buffer) outside = spv_never(s, within(x, offset, m->last));
        if (buffer) place = add64(s, place, x->base);
        const u32 first = begins == 0 ? place : add64(s, place, L(begins));
        u32 closely = spv_either(s, crooked, beyond_seen(g, first, bytes, changes));
        if (outside != 0) closely = spv_either(s, closely, outside);
        const u32 look_closely = spv_if(s, closely);
        {
          const u32 none = spv_label(s), there = spv_label(s), done = spv_label(s);
          spv_fork(s, outside != 0 ? spv_either(s, crooked, outside) : crooked, none, there, done);
          spv_at(s, none);
          spv_store(s, goes, spv_bool(s, false));
          // Beyond a buffer's end nothing's written, and what's read is 0. Some of it within and some not is rare, and the CPU's; and so is a
          // buffer of more than 32 bits, near the end of those.
          u32 odd = crooked;
          if (buffer && !all_or_none && vector) odd = spv_either(s, odd, within(x, offset, m->first));
          if (narrow != 0) odd = spv_either(s, odd, spv_compare(s, OpIEqual, x->size32, N(ONES)));
          const u32 wrong = spv_if(s, odd);
          spv_store(s, x->bad, N(GPU_ODD));
          spv_fi(s, wrong);
          for (u32 q = 0; q < results && back != 0 && buffer; q++)
            for (u32 h = 0; h < (row ? 1 : each); h++) spv_store(s, got[q][h], N(0));
          spv_goto(s, done);
          spv_at(s, there);
          distance(g, first, bytes, !vector, changes, true, x->bad, x->missing);
          spv_store(s, goes, spv_compare(s, OpIEqual, spv_load(s, U, x->bad), N(ONES)));
          spv_fi(s, done);
        }
        spv_fi(s, look_closely);
        // From here on it's the GPU's address.
        place = add64(s, place, spv_load(s, T(U64_), g->seen_far[changes]));
      }
      if (twice) spv_store(s, at_there, place);
      else going = spv_if(s, spv_load(s, T(BOOL_), goes));
    } else place = spv_load(s, kind, at_there);
    for (u32 r = 0; r < rows && (pass == 1 || !twice); r++) {
      // (Words of a row: numbers of 64 bits are two.)
      const u32 far_on = 4 * r * all, by = spv_add(s, spv_shl(s, gl_lane(g), N(2)), N(far_on));
      const u32 there = (r + 1) * all <= words ? 0 : spv_if(s, spv_compare(s, OpULessThan, by, N(4 * words)));
      if (m->shared) {
        const u32 word = shared_word(g, spv_shr(s, spv_add(s, place, by), N(2)));
        if (m->write) spv_store(s, word, values[r][0]);
        else spv_store(s, got[r][0], spv_load(s, U, word));
      } else {
        const u32 where = add64(s, place, longer(s, by));
        if (m->write) spv_poke(s, U, where, values[r][0], 4);
        else spv_store(s, got[r][0], spv_peek(s, U, where, 4));
      }
      if (there != 0) spv_fi(s, there);
    }
    u32 q = 0;
    for (u32 n = m->first; n <= m->last && !row && (pass == 1 || !twice); n++) {
      if (m->some && !(m->mask >> n & 1)) continue;
      const u32 where = m->shared ? spv_add(s, place, N(n * m->size)) : n == 0 ? place : add64(s, place, L(n * m->size));
      u32 value[2] = {0};
      for (u32 p = 0; p < (m->atomic ? m->given : m->write); p++) {
        const u32 *const w = values[m->atomic ? p : q];
        value[p] = each == 2 ? pair(s, w[0], w[1]) : w[0];
      }
      if (m->write) store(x, where, value[0]);
      else {
        const u32 r = m->atomic ? atomic(x, where, value[0], value[1]) : load(x, where);
        const u32 two = back != 0 && each == 2 ? MAKE(s, OpBitcast, T(V2_), r) : 0;
        for (u32 h = 0; h < each && back != 0; h++) spv_store(s, got[q][h], each == 2 ? part(s, two, h) : r);
      }
      q++;
    }
    if (going != 0) spv_fi(s, going);
    if (good != 0) spv_fi(s, good);
    spv_fi(s, does);
    if (pass == 0) gc_stop_if_any(g, x->bad, x->missing, x->more, b, k);
  }

  for (u32 r = 0; r < rows && back != 0; r++) {
    in_row(g, m->to, r, words, at);
    u32 v = spv_load(s, U, got[r][0]);
    if (words - r * all > 1) gl_write(g, at, 4, v, kept);
    else gc_put(g, at[0], 4, gl_of_lane(g, U, v, N(0)), kept);
  }
  for (u32 q = 0; q < back && !row; q++)
    for (u32 h = 0; h < each; h++) {
      const u32 reg = m->to + (m->turned ? q * m->room : q * m->step) + 4 * h, v = spv_load(s, U, got[q][h]);
      if (one) gc_put(g, (i32)reg, room, gl_of_lane(g, U, v, N(0)), kept);
      else {
        in_registers(g, i, reg, m->room, at);
        gl_write(g, at, room, v, kept);
      }
    }
}

void gc_send(struct gc *g, const struct gc_step *step, const struct gc_block *b, u32 k) {
  struct spirv *const s = &g->s;
  const struct inst *const i = &step->i;
  struct sends sends = {.g = g, .s = s, .i = i}, *const x = &sends;
  if (i->function == TO_SAMPLER) {
    gc_sample(g, step, b, k);
    return;
  }
  if (i->function == TO_GATEWAY) {
    // (Twice without waiting in between: nobody does that.)
    gc_stop_if(g, spv_compare(s, OpINotEqual, spv_load(s, T(U32_), g->sent), N(0)), b, k, GPU_ODD, 0, 0);
    spv_store(s, g->sent, N(1));
    return;
  }
  if ((i->descriptor & 63) == FENCE) {
    fence(g);
    return;
  }
  const char *const why = take_apart(i, &x->m);
  if (why != NULL) {
    gc_fail(g, "%s", why);
    return;
  }
  const struct sending *const m = &x->m;
  if (!m->write && !m->atomic && m->to == GC_NONE) return;
  if (g->lane) {
    send_by_lane(x, step, b, k);
    return;
  }
  const u32 mask = gc_mask(g, i), lanes = m->lanes;
  // A message for no lane isn't sent.
  const u32 some = i->no_mask && i->predicate == P_NONE ? 0 : spv_if(s, spv_compare(s, OpINotEqual, mask, N(0)));
  x->bad = spv_local_of(s, T(U32_), N(ONES));
  // (It may be in a loop: what was wrong the last time has stopped the thread.)
  if (g->missing == 0) g->missing = spv_local_of(s, T(U64_), L(0));
  x->missing = g->missing;
  bool known;
  u32 which;
  x->more = N(m->write || (m->atomic && m->op != A_LOAD));
  if (names_buffer(g, step, m, &known, &which)) {
    find_buffer(x, step, known, which);
    stop_if_bad(x, b, k);
    x->more = N(m->write || (m->atomic && m->op != A_LOAD));
  }

  // Addresses, and the numbers that are sent, where a loop finds them.
  const u32 each = m->room == 8 ? 2 : 1, given = m->atomic ? m->given : m->write ? m->many : 0, back = m->write || m->to == GC_NONE ? 0 : m->many;
  const u32 wide = m->address == 8 ? U64_ : U32_, at_array = array_of(g, m->address == 8 ? &g->at_long : &g->at_short, wide, LANES);
  const u32 there = array_of(g, &g->there, U64_, 3 * LANES), numbers = array_of(g, &g->numbers, U32_, 31 * 16);
  for (u32 n = 0; n < lanes; n++) spv_store(s, element(s, at_array, T(wide), N(n)), gc_bits(g, (i32)(m->from + n * m->address), m->address));
#define NUMBER(lane, q, half) spv_add(s, spv_mul(s, lane, N((given > back ? given : back) * each)), N((q) * each + (half)))
  for (u32 n = 0; n < lanes; n++)
    for (u32 q = 0; q < given; q++)
      for (u32 h = 0; h < each; h++) {
        const u32 reg = m->more + (m->turned ? q * m->room : q * m->step + n * m->room) + 4 * h;
        spv_store(s, element(s, numbers, T(U32_), NUMBER(N(n), q, h)), gc_bits(g, (i32)reg, m->room < 4 ? m->room : 4));
      }

  // First all lanes' pages are looked for; what's read is read at once.
  const bool twice = m->write || m->atomic;
  for (u32 pass = 0; pass < (twice ? 2 : 1); pass++) {
    const struct spv_for f = spv_for(s, N(lanes));
    const u32 runs = spv_if(s, spv_compare(s, OpINotEqual, spv_and(s, spv_shr(s, mask, f.n), N(1)), N(0)));
    u32 at = address_of(x, spv_load(s, T(wide), element(s, at_array, T(wide), f.n)));
    // (Whoever isn't at a multiple is the CPU's.)
    if (m->size > 1 && pass == 0) {
      const u32 odd = spv_if(s, spv_compare(s, OpINotEqual, spv_and(s, m->shared ? at : shorter(s, at), N(m->size - 1)), N(0)));
      spv_store(s, x->bad, N(GPU_ODD));
      spv_fi(s, odd);
    }
    // Beyond a buffer's end nothing's written, and what's read is 0.
    u32 inside = 0;
    if (x->base != 0) {
      for (u32 q = 0; q < back; q++)
        for (u32 h = 0; h < each; h++) spv_store(s, element(s, numbers, T(U32_), NUMBER(f.n, q, h)), N(0));
      inside = spv_if(s, within(x, at, m->turned && m->write ? m->last : m->first));
    }
    const u32 offset = at;
    if (x->base != 0) at = add64(s, at, x->base);
    struct found v = {.at = at};
    if (m->shared) {
      // (Beyond its end: for the CPU, too.)
      const u32 last = spv_add(s, at, N((m->last + 1) * m->size)), bad = spv_if(s, spv_compare(s, OpUGreaterThan, last, N(g->a->slm)));
      spv_store(s, x->bad, N(GPU_ODD));
      spv_fi(s, bad);
    } else if (pass == 0) {
      v = look(x, at);
      if (twice) {
        spv_store(s, element(s, there, T(U64_), f.n), v.near);
        if (v.crosses != 0) spv_store(s, element(s, there, T(U64_), spv_add(s, f.n, N(LANES))), v.end);
      }
    } else {
      v.near = spv_load(s, T(U64_), element(s, there, T(U64_), f.n));
      if (m->first != m->last) {
        v.crosses = 1;
        v.end = spv_load(s, T(U64_), element(s, there, T(U64_), spv_add(s, f.n, N(LANES))));
      }
    }
    if (pass == 0 && twice) {
      if (inside != 0) spv_fi(s, inside);
      spv_fi(s, runs);
      spv_rof(s, &f);
      stop_if_bad(x, b, k);
      continue;
    }
    // (What isn't there isn't read: the thread stops then.)
    const u32 fine = twice ? 0 : spv_if(s, spv_compare(s, OpIEqual, spv_load(s, T(U32_), x->bad), N(ONES)));
    u32 q = 0;
    for (u32 n = m->first; n <= m->last; n++) {
      if (m->some && !(m->mask >> n & 1)) continue;
      const u32 part_of = x->base != 0 && n != m->first && !(m->turned && m->write) ? spv_if(s, within(x, offset, n)) : 0;
      const u32 where = m->shared ? spv_add(s, at, N(n * m->size)) : place_of(x, &v, n);
      u32 value[2] = {0};
      if (m->write || m->atomic)
        for (u32 p = 0; p < (m->atomic ? m->given : 1); p++) {
          u32 w[2];
          for (u32 h = 0; h < each; h++) w[h] = spv_load(s, T(U32_), element(s, numbers, T(U32_), NUMBER(f.n, m->atomic ? p : q, h)));
          value[p] = each == 2 ? pair(s, w[0], w[1]) : w[0];
        }
      if (m->write) store(x, where, value[0]);
      else {
        const u32 r = m->atomic ? atomic(x, where, value[0], value[1]) : load(x, where);
        if (back != 0) {
          if (each == 1) spv_store(s, element(s, numbers, T(U32_), NUMBER(f.n, q, 0)), r);
          else {
            const u32 two = MAKE(s, OpBitcast, T(V2_), r);
            for (u32 h = 0; h < 2; h++) spv_store(s, element(s, numbers, T(U32_), NUMBER(f.n, q, h)), part(s, two, h));
          }
        }
      }
      if (part_of != 0) spv_fi(s, part_of);
      q++;
    }
    if (fine != 0) spv_fi(s, fine);
    if (inside != 0) spv_fi(s, inside);
    spv_fi(s, runs);
    spv_rof(s, &f);
    if (!twice) stop_if_bad(x, b, k);
  }
  // And what came back, for those that ran.
  for (u32 n = 0; n < lanes && back != 0; n++) {
    const u32 runs = i->no_mask && i->predicate == P_NONE ? 0 : spv_compare(s, OpINotEqual, spv_and(s, mask, N(BIT(n))), N(0));
    for (u32 q = 0; q < back; q++)
      for (u32 h = 0; h < each; h++) {
        const u32 reg = m->to + (m->turned ? q * m->room : q * m->step + n * m->room) + 4 * h;
        gc_put(g, (i32)reg, m->room < 4 ? m->room : 4, spv_load(s, T(U32_), element(s, numbers, T(U32_), NUMBER(N(n), q, h))), runs);
      }
  }
#undef NUMBER
  if (some != 0) spv_fi(s, some);
}
