// Messages to memory for sixteen lanes at once: what's usual of eu_mem.c's,
// which has to come to the same (tests/eu_mem.c). It's compiled twice, for any
// CPU and for x86-64-v3, by eu_mem_any.c and eu_mem_v3.c.
//
// A message is done in two steps: where each lane's numbers are in the host's
// memory (find()), and moving them from there to registers or back (load_32()
// and so on). Nothing's changed by the first: if it meets anything that isn't
// there, or that there's something to be said of, eu_mem.c does it all. There's
// a function for each pair of them, which is chosen once, when the instruction
// is read (eu_memory_ready()).
//
// Pages are looked for lane by lane, unless all are in one, and numbers are
// loaded so: AVX2's gathers take as long for the one and longer for the other
// (measured on a Zen 3), and much longer where they're mended by microcode.
#include "eu_mem.h"
#include <string.h>
#ifdef __SSE2__
#include <immintrin.h>
#endif

#define INLINE static inline __attribute__((always_inline))
#define UNLIKELY(x) __builtin_expect((x) != 0, 0)
typedef u32 uints __attribute__((vector_size(64), aligned(4), may_alias));
typedef u32 eight __attribute__((vector_size(32), aligned(4), may_alias));
typedef u32 four __attribute__((vector_size(16), aligned(1), may_alias));
typedef u32 two __attribute__((vector_size(8), aligned(1), may_alias));
typedef u64 ulongs __attribute__((vector_size(128), aligned(8), may_alias));
typedef i32 ints __attribute__((vector_size(64), aligned(4), may_alias));
typedef i64 longs __attribute__((vector_size(128), aligned(8), may_alias));
typedef u32 one32 __attribute__((aligned(1), may_alias));

// ------------------------------------------------------------- lanes' masks

/** Those of 32 bits, and of 64, whose lane is in mask, are all ones. */
INLINE uints lanes32(u32 mask) {
  const uints one = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768};
  return (uints)(((uints){0} + mask & one) == one);
}
INLINE ulongs lanes64(u32 mask) {
  const ulongs one = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768};
  return (ulongs)(((ulongs){0} + mask & one) == one);
}
INLINE uints more_of(uints a, u32 b) { return __builtin_elementwise_max(a, (uints){0} + b); }
/** The lanes whose numbers are all ones, of 0 and those. */
INLINE u32 which(uints v) {
#ifdef __AVX2__
  __m256 h[2];
  memcpy(h, &v, 64);
  return (u32)_mm256_movemask_ps(h[0]) | (u32)_mm256_movemask_ps(h[1]) << 8;
#elif defined(__SSE2__)
  __m128i q[4];
  memcpy(q, &v, 64);
  return (u32)_mm_movemask_epi8(_mm_packs_epi16(_mm_packs_epi32(q[0], q[1]), _mm_packs_epi32(q[2], q[3])));
#else
  u32 r = 0;
  for (int n = 0; n < 16; n++) r |= (v[n] >> 31) << n;
  return r;
#endif
}
INLINE bool any_bit32(uints v) {
#ifdef __AVX2__
  __m256i q[2];
  memcpy(q, &v, 64);
  const __m256i all = _mm256_or_si256(q[0], q[1]);
  return !_mm256_testz_si256(all, all);
#else
  u32 all = 0;
  for (int n = 0; n < 16; n++) all |= v[n];
  return all != 0;
#endif
}
INLINE bool any_bit(ulongs v) {
#ifdef __AVX2__
  __m256i q[4];
  memcpy(q, &v, 128);
  const __m256i all = _mm256_or_si256(_mm256_or_si256(q[0], q[1]), _mm256_or_si256(q[2], q[3]));
  return !_mm256_testz_si256(all, all);
#else
  u64 all = 0;
  for (int n = 0; n < 16; n++) all |= v[n];
  return all != 0;
#endif
}

// -------------------------------------------------------------------- pages

INLINE u8 *page_there(struct card *c, struct thread *t, u64 va, bool write) {
  const u64 page = (va & ADDRESS_BITS) / PAGE;
  const struct page_seen *const p = page_seen(page, write);
  return UNLIKELY(p->page != page + eu_seen.key) ? eu_memory_page(c, t, va & ADDRESS_BITS, write) : p->at;
}
/** What's read is put together if it's on two pages. (What's written so is eu_mem.c's.) */
static __attribute__((noinline)) u8 *on_two_pages(struct card *c, struct thread *t, u64 va, const u8 *first, u32 span, bool write, u8 *over) {
  const u32 part = PAGE - (u32)(va % PAGE);
  const u8 *const second = write ? NULL : page_there(c, t, va + part, false);
  if (second == NULL) return NULL;
  memcpy(over, first, part);
  memcpy(over + part, second, span - part);
  return over;
}
/** Of each lane by itself, wherever it is. */
INLINE bool in_pages(struct card *c, struct thread *t, const u64 *va, u32 lanes, u32 span, bool write, u8 **at, u8 (*over)[64]) {
  for (; lanes != 0; lanes &= lanes - 1) {
    const u32 n = (u32)__builtin_ctz(lanes), in = (u32)(va[n] % PAGE);
    u8 *const page = page_there(c, t, va[n], write);
    if (UNLIKELY(page == NULL)) return false;
    at[n] = page + in;
    if (UNLIKELY(in + span > PAGE) && (at[n] = on_two_pages(c, t, va[n], page + in, span, write, over[n])) == NULL) return false;
  }
  return true;
}
/** Of sixteen lanes: which entry of eu_seen each needs, and what that has to say, is worked out for all at once. */
static __attribute__((noinline)) bool in_many_pages(struct card *c, struct thread *t, const ulongs *where, u32 lanes, u32 span, bool write, u8 *nowhere,
                                                    u8 **at, u8 (*over)[64]) {
  const ulongs va = *where, page = (va & ADDRESS_BITS) >> 12, in = va & (PAGE - 1);
  const u8 *const seen = (const u8 *)eu_seen.pages[write];
  _Alignas(64) u64 entry[16], says[16], there[16];
  *(ulongs *)(void *)entry = PAGE_KEPT(page) * sizeof(struct page_seen);
  *(ulongs *)(void *)says = page + eu_seen.key;
  if (lanes != 0xffff) *(ulongs *)(void *)there = (ulongs){0} + (u64)nowhere;
  for (u32 left = lanes; left != 0; left &= left - 1) {
    const u32 n = (u32)__builtin_ctz(left);
    const struct page_seen *const p = (const struct page_seen *)(const void *)(seen + entry[n]);
    there[n] = (u64)p->at;
    if (UNLIKELY(p->page != says[n]) && (there[n] = (u64)eu_memory_page(c, t, va[n] & ADDRESS_BITS, write)) == 0) return false;
  }
  const ulongs on = lanes64(lanes), pages = *(const ulongs *)(const void *)there;
  *(ulongs *)(void *)at = pages + (in & on);
  const ulongs ends = (ulongs)(in > PAGE - span) & on;
  if (UNLIKELY(any_bit(ends)))
    for (; lanes != 0; lanes &= lanes - 1) {
      const u32 n = (u32)__builtin_ctz(lanes);
      if (in[n] > PAGE - span && (at[n] = on_two_pages(c, t, va[n], at[n], span, write, over[n])) == NULL) return false;
    }
  return true;
}
/** Of sixteen lanes, most often all in one page; they're at `from` + `in`, or, for those that don't run, nowhere. */
INLINE bool sixteen(struct card *c, struct thread *t, u64 from, ulongs in, u32 lanes, u32 span, bool write, u8 *nowhere, u8 **at, u8 (*over)[64]) {
  const ulongs va = in + from;
  _Alignas(64) u64 each[16];
  memcpy(each, &va, sizeof each);
  const u64 first = each[__builtin_ctz(lanes)];
  ulongs apart = ((va ^ first) | ((va + (span - 1)) ^ first)) & ~(u64)(PAGE - 1);
  const bool all = lanes == 0xffff;
  const ulongs on = all ? (ulongs){0} : lanes64(lanes);
  if (!all) apart &= on;
  if (any_bit(apart)) return in_many_pages(c, t, &va, lanes, span, write, nowhere, at, over);
  u8 *const page = page_there(c, t, first, write);
  if (UNLIKELY(page == NULL)) return false;
  ulongs to = va + ((u64)page - (first & ~(u64)(PAGE - 1)));
  if (!all) to = (to & on) | (~on & (u64)nowhere);
  memcpy(at, &to, sizeof to);
  return true;
}
/** The same for places in a buffer that has less than 4 GiB: half as much to reckon with. */
INLINE bool sixteen_near(struct card *c, struct thread *t, u64 from, uints in, u32 lanes, u32 span, bool write, u8 *nowhere, u8 **at, u8 (*over)[64]) {
  // (Counted from where the buffer's first page begins.)
  in += (u32)(from % PAGE);
  from -= from % PAGE;
  _Alignas(64) u32 each[16];
  memcpy(each, &in, sizeof each);
  const u32 first = each[__builtin_ctz(lanes)];
  uints apart = ((in ^ first) | ((in + (span - 1)) ^ first)) & ~(u32)(PAGE - 1);
  const bool all = lanes == 0xffff;
  const uints on = all ? (uints){0} : lanes32(lanes);
  if (!all) apart &= on;
  if (any_bit32(apart)) {
    const ulongs va = __builtin_convertvector(in, ulongs) + from;
    return in_many_pages(c, t, &va, lanes, span, write, nowhere, at, over);
  }
  u8 *const page = page_there(c, t, from + first, write);
  if (UNLIKELY(page == NULL)) return false;
  ulongs to = __builtin_convertvector(in & (PAGE - 1), ulongs) + (u64)page;
  if (!all) {
    const ulongs those = (ulongs)__builtin_convertvector((ints)on, longs);
    to = (to & those) | (~those & (u64)nowhere);
  }
  memcpy(at, &to, sizeof to);
  return true;
}

// ------------------------------------------------------- where lanes' numbers are

/** What a message is to: all of the context's memory, by 64 bits; a buffer; bytes that are here (shared memory, the URB). */
enum to { MEMORY, SURFACE, BYTES };
/** What's done there: atomic operations need numbers to be at multiples of their size. */
enum why { TO_READ, TO_WRITE, TO_READ_ONE, TO_CHANGE };

/** What lanes that don't run are told, and those beyond a buffer's end: 0 is read there, and what's written is lost. */
static const _Alignas(64) u8 zeros[64];
static _Thread_local _Alignas(64) u8 lost[64];

static __attribute__((noinline)) bool look_for_surface(struct card *c, struct thread *t, struct sending *m, u64 state, u64 table, struct place *to) {
  const u64 before = state;
  if (m->how == SLOT) {
    const u8 *const page = table % 4 != 0 ? NULL : page_there(c, t, table, false);
    if (page == NULL) return false;
    state += *(const one32 *)(const void *)(page + table % PAGE) & ~63u;
  }
  const u32 n = place_kept(state);
  if (eu_seen.places[n].state != state + 1 && !eu_memory_state(c, t, state)) return false;
  *to = eu_seen.places[n].place;
  to->at += t->number * eu_seen.places[n].each;
  // (One that ends beyond all addresses is for who's slower.)
  if ((to->at | to->size) > ADDRESS_BITS / 2) return false;
  if (eu_seen.places[n].each == 0) {
    m->last.age = eu_seen.age;
    m->last.state = before;
    m->last.table = table;
    m->last.place = *to;
  }
  return true;
}
/** Where a message with addresses of 32 bits goes: a buffer, or all of memory from somewhere on. */
INLINE bool surface_of_message(struct card *c, struct thread *t, struct sending *m, struct place *to) {
  if (m->how == FLAT || m->stateless) {
    // (That's as good as without an end.)
    *to = (struct place){m->stateless ? t->general & ADDRESS_BITS : 0, 1ull << 33};
    return to->at <= ADDRESS_BITS - (1ull << 34);
  }
  // By the binding table it's in, or by where its state is.
  u64 state, table = 0;
  if (m->how == SLOT) {
    state = t->surfaces;
    table = t->binding_table + m->state;
  } else {
    u32 offset = m->state;
    if (m->in_a0) memcpy(&offset, t->arf + ADDRESS + m->a0, 4);
    state = (m->how == STATE_AT ? t->surfaces : t->bindless) + (offset & ~63u);
  }
  if (UNLIKELY(m->last.age != eu_seen.age || m->last.state != state || m->last.table != table)) return look_for_surface(c, t, m, state, table, to);
  *to = m->last.place;
  return true;
}
INLINE bool place_of(struct card *c, struct thread *t, struct sending *m, enum to where, struct place *to) {
  if (where == SURFACE) return surface_of_message(c, t, m, to);
  if (where == MEMORY) *to = (struct place){(u64)m->more + (m->stateless ? t->general : 0), 0};
  else *to = m->sfid == TO_SLM ? (struct place){(u64)t->slm, t->slm_bytes} : (struct place){(u64)t->urb_bytes, t->urb_size};
  return where == MEMORY || (to->at != 0 && to->size >= m->span);
}

/** Where lanes' numbers are; and room for those that lie on two pages. */
struct found {
  _Alignas(64) u8 *at[LANES];
  _Alignas(64) u8 over[LANES][64];
};
/**
 * Finds them for the lanes in mask of the first sixteen (r: 0) or the others (1), of which there's one at least; false: they aren't all there,
 * or something's to be said of them: eu_memory() has to do it. The others of the sixteen are told a place, too, where nothing is or what's
 * written is lost (atomics: NULL).
 */
INLINE bool find(struct card *c, struct thread *t, struct sending *m, u32 lanes, u32 r, struct found *f, enum to where, enum why why) {
  struct place to;
  if (UNLIKELY(!place_of(c, t, m, where, &to))) return false;
  const bool write = why == TO_WRITE || why == TO_CHANGE, one = why >= TO_READ_ONE;
  u8 *const nowhere = one ? NULL : write ? lost : (u8 *)zeros;
  const u32 span = m->span, align = one ? m->size - 1u : 0;
  u8 **const at = f->at + 16 * r, (*const over)[64] = f->over + 16 * r;
  const u8 *const from = registers(t) + m->addresses;
  if (one && where != BYTES && (to.at & align) != 0) return false;
  if (where == MEMORY) {
    const ulongs va = *(const ulongs *)(const void *)(from + 128 * r);
    if (one && any_bit(va & align & lanes64(lanes))) return false;
    return sixteen(c, t, to.at, va, lanes, span, write, nowhere, at, over);
  }
  uints in = *(const uints *)(const void *)(from + 64 * r) + (u32)m->more;
  if (where == BYTES && m->sfid == TO_SLM) in &= 0xffffff;
  if (one && any_bit32(in & align & lanes32(lanes))) return false;
  // The last place all of a lane's numbers are there from.
  const bool small = where == SURFACE && to.size < span;
  const u64 most = to.size - span;
  const u32 last = small ? 0 : most > ONES ? ONES : (u32)most;
  uints ends = small ? ~(uints){0} : more_of(in, last) ^ last;
  if (lanes != 0xffff) ends &= lanes32(lanes);
  if (UNLIKELY(any_bit32(ends))) {
    // Buffers know how large they are: so do their readers rely on it (robustBufferAccess). But some of a vector may still be there; and
    // of shared memory's end there's something to say.
    const u32 beyond = (small ? 0xffff : which((uints)(in > last))) & lanes;
    if (where == BYTES || to.size > ONES || (which((uints)(in >= (u32)to.size)) & beyond) != beyond) return false;
    lanes &= ~beyond;
    if (lanes == 0) {
      for (u32 n = 0; n < 16; n++) at[n] = nowhere;
      return true;
    }
  }
  if (where == BYTES) {
    ulongs there = __builtin_convertvector(in, ulongs) + to.at;
    if (lanes != 0xffff) {
      const ulongs on = lanes64(lanes);
      there = (there & on) | (~on & (u64)nowhere);
    }
    memcpy(at, &there, sizeof there);
    return true;
  }
  if (UNLIKELY(to.size > ONES - 2 * PAGE)) return sixteen(c, t, to.at, __builtin_convertvector(in, ulongs), lanes, span, write, nowhere, at, over);
  return sixteen_near(c, t, to.at, in, lanes, span, write, nowhere, at, over);
}
/** The same for a few lanes, one after the other; of the rest nothing's told. */
INLINE bool find_few(struct card *c, struct thread *t, struct sending *m, u32 mask, struct found *f, enum to where, enum why why) {
  struct place to;
  if (UNLIKELY(!place_of(c, t, m, where, &to))) return false;
  const u32 span = m->span;
  const u8 *const from = registers(t) + m->addresses;
  u64 va[LANES];
  for (u32 left = mask; left != 0; left &= left - 1) {
    const u32 n = (u32)__builtin_ctz(left);
    if (where == MEMORY) {
      va[n] = ((const u64 *)(const void *)from)[n] + to.at;
      continue;
    }
    u32 in = ((const u32 *)(const void *)from)[n] + (u32)m->more;
    if (where == BYTES && m->sfid == TO_SLM) in &= 0xffffff;
    if (UNLIKELY(to.size < span || in > to.size - span)) {
      if (where == BYTES || in < to.size) return false;
      f->at[n] = why != TO_READ ? lost : (u8 *)zeros;
      mask &= ~BIT(n);
    } else if (where == BYTES) f->at[n] = (u8 *)to.at + in;
    else va[n] = to.at + in;
  }
  return where == BYTES || in_pages(c, t, va, mask, span, why != TO_READ, f->at, f->over);
}

// ------------------------------------------------------------------ numbers

/** A row of registers, of which only lanes that run get what's new. */
INLINE void put(u8 *to, uints v, u32 lanes, uints on) {
  if (lanes != 0xffff) v = (v & on) | (*(const uints *)(const void *)to & ~on);
  memcpy(to, &v, 64);
}
INLINE uints column(u8 *const *at, u32 from) {
#define ONE(n) *(const one32 *)(const void *)(at[n] + from)
  return (uints){ONE(0), ONE(1), ONE(2), ONE(3), ONE(4), ONE(5), ONE(6), ONE(7), ONE(8), ONE(9), ONE(10), ONE(11), ONE(12), ONE(13), ONE(14), ONE(15)};
#undef ONE
}
INLINE four join(two a, two b) { return __builtin_shufflevector(a, b, 0, 1, 2, 3); }
INLINE eight pair(four a, four b) { return __builtin_shufflevector(a, b, 0, 1, 2, 3, 4, 5, 6, 7); }
INLINE uints both(eight a, eight b) { return __builtin_shufflevector(a, b, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15); }
/** Of eight lanes the first two numbers: the even and the odd ones. */
INLINE void two_of_eight(u8 *const *at, eight *x, eight *y) {
#define TWO(n) *(const two *)(const void *)at[n]
  const eight a = pair(join(TWO(0), TWO(1)), join(TWO(4), TWO(5))), b = pair(join(TWO(2), TWO(3)), join(TWO(6), TWO(7)));
#undef TWO
  *x = __builtin_shufflevector(a, b, 0, 2, 8, 10, 4, 6, 12, 14);
  *y = __builtin_shufflevector(a, b, 1, 3, 9, 11, 5, 7, 13, 15);
}
/** Rows and columns change places, in each half: of four lanes' four numbers four times one of each lane. It's its own reverse. */
INLINE void turn(eight v[4]) {
  const eight a = __builtin_shufflevector(v[0], v[1], 0, 8, 1, 9, 4, 12, 5, 13), b = __builtin_shufflevector(v[2], v[3], 0, 8, 1, 9, 4, 12, 5, 13);
  const eight c = __builtin_shufflevector(v[0], v[1], 2, 10, 3, 11, 6, 14, 7, 15), d = __builtin_shufflevector(v[2], v[3], 2, 10, 3, 11, 6, 14, 7, 15);
  v[0] = __builtin_shufflevector(a, b, 0, 1, 8, 9, 4, 5, 12, 13);
  v[1] = __builtin_shufflevector(a, b, 2, 3, 10, 11, 6, 7, 14, 15);
  v[2] = __builtin_shufflevector(c, d, 0, 1, 8, 9, 4, 5, 12, 13);
  v[3] = __builtin_shufflevector(c, d, 2, 3, 10, 11, 6, 7, 14, 15);
}
/** One to four numbers of 32 bits for each lane. */
INLINE void load_32(u8 *reg, const struct sending *m, u32 mask, u8 *const *at, u32 many) {
  for (u32 r = 0; r < m->rows; r++, at += 16) {
    const u32 lanes = mask >> 16 * r & 0xffff;
    if (lanes == 0) continue;
    const uints on = lanes == 0xffff ? (uints){0} : lanes32(lanes);
    u8 *const to = reg + m->to + 64 * r;
    if (many == 1) put(to, column(at, 0), lanes, on);
    if (many == 2 || many == 3) {
      eight x[2], y[2];
      two_of_eight(at, &x[0], &y[0]);
      two_of_eight(at + 8, &x[1], &y[1]);
      const uints z = many == 3 ? column(at, 8) : (uints){0};
      put(to, both(x[0], x[1]), lanes, on);
      put(to + m->step, both(y[0], y[1]), lanes, on);
      if (many == 3) put(to + 2 * m->step, z, lanes, on);
    }
    if (many == 4) {
      eight v[2][4];
      for (u32 h = 0; h < 2; h++) {
        for (u32 n = 0; n < 4; n++) v[h][n] = pair(*(const four *)(const void *)at[8 * h + n], *(const four *)(const void *)at[8 * h + n + 4]);
        turn(v[h]);
      }
      for (u32 k = 0; k < 4; k++) put(to + k * m->step, both(v[0][k], v[1][k]), lanes, on);
    }
  }
}
/** (Lanes in their order, as several may write to the same place.) */
INLINE void store_32(const u8 *reg, const struct sending *m, u32 mask, u8 *const *at, u32 many) {
  for (u32 r = 0; r < m->rows; r++, at += 16) {
    if ((mask >> 16 * r & 0xffff) == 0) continue;
    const u8 *const from = reg + m->data + 64 * r;
    if (many == 1)
      for (u32 n = 0; n < 16; n++) *(one32 *)(void *)at[n] = ((const u32 *)(const void *)from)[n];
    else {
      _Alignas(32) u32 all[16][4];
      for (u32 h = 0; h < 2; h++) {
        eight v[4] = {{0}};
        for (u32 k = 0; k < many; k++) v[k] = *(const eight *)(const void *)(from + k * m->step + 32 * h);
        turn(v);
        for (u32 n = 0; n < 4; n++) {
          memcpy(all[8 * h + n], &v[n], 16);
          memcpy(all[8 * h + n + 4], (const u8 *)&v[n] + 16, 16);
        }
      }
      for (u32 n = 0; n < 16; n++) memcpy(at[n], all[n], 4 * many);
    }
  }
}
/** Any other: `size` bytes in memory, `room` in registers. */
INLINE void load_any(u8 *reg, const struct sending *m, u32 mask, u8 *const *at, u32 size, u32 room, u32 many) {
  for (u32 left = mask; left != 0; left &= left - 1) {
    const u32 n = (u32)__builtin_ctz(left);
    for (u32 k = 0; k < many; k++) {
      u64 x = 0;
      memcpy(&x, at[n] + k * size, size);
      memcpy(reg + m->to + k * m->step + n * room, &x, room);
    }
  }
}
INLINE void store_any(u8 *reg, const struct sending *m, u32 mask, u8 *const *at, u32 size, u32 room, u32 many) {
  for (u32 left = mask; left != 0; left &= left - 1) {
    const u32 n = (u32)__builtin_ctz(left);
    for (u32 k = 0; k < many; k++) memcpy(at[n] + k * size, reg + m->data + k * m->step + n * room, size);
  }
}

// ------------------------------------------------------------------ atomics

/** What's there afterwards: of whole numbers here, and of floats by eu_mem.c. */
#define AFTER(TYPE, SIGNED) \
  INLINE TYPE after_##TYPE(u32 op, TYPE was, TYPE x, TYPE y) { \
    switch (op) { \
    case ADD_ONE: return was + 1; \
    case SUB_ONE: return was - 1; \
    case A_LOAD: return was; \
    case A_STORE: return x; \
    case A_ADD: return was + x; \
    case A_SUB: return was - x; \
    case A_MIN: return (SIGNED)was < (SIGNED)x ? was : x; \
    case A_MAX: return (SIGNED)was > (SIGNED)x ? was : x; \
    case A_UMIN: return was < x ? was : x; \
    case A_UMAX: return was > x ? was : x; \
    case A_SWAP_IF: return was == x ? y : was; \
    case A_AND: return was & x; \
    case A_OR: return was | x; \
    case A_XOR: return was ^ x; \
    } \
    return (TYPE)eu_atomic(op, was, x, y, sizeof(TYPE)); \
  } \
  /** For each lane, one after the other. alone: nobody else can have that memory now (it's a group's). */ \
  INLINE void change_##TYPE(const struct sending *m, u32 mask, u8 *const *at, const TYPE *x, TYPE *was, bool alone, u32 op) { \
    const TYPE *const y = x + m->step / sizeof(TYPE); \
    for (; mask != 0; mask &= mask - 1) { \
      const u32 n = (u32)__builtin_ctz(mask); \
      TYPE *const here = (TYPE *)(void *)at[n]; \
      /* (Beyond a buffer's end nothing's done, and 0 comes back.) */ \
      if (UNLIKELY(here == NULL)) was[n] = 0; \
      else if (op == A_LOAD) was[n] = __atomic_load_n(here, __ATOMIC_SEQ_CST); \
      else if (alone) { \
        was[n] = *here; \
        *here = after_##TYPE(op, was[n], x[n], y[n]); \
      } else if (op == A_STORE) was[n] = __atomic_exchange_n(here, x[n], __ATOMIC_SEQ_CST); \
      else if (op == A_ADD || op == ADD_ONE) was[n] = __atomic_fetch_add(here, op == A_ADD ? x[n] : 1, __ATOMIC_SEQ_CST); \
      else if (op == A_SUB || op == SUB_ONE) was[n] = __atomic_fetch_sub(here, op == A_SUB ? x[n] : 1, __ATOMIC_SEQ_CST); \
      else { \
        TYPE old = __atomic_load_n(here, __ATOMIC_SEQ_CST); \
        while (!__atomic_compare_exchange_n(here, &old, after_##TYPE(op, old, x[n], y[n]), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {} \
        was[n] = old; \
      } \
    } \
  } \
  static void change_some_##TYPE(const struct sending *m, u32 mask, u8 *const *at, const TYPE *x, TYPE *was, bool alone) { \
    switch (m->op) { \
      EACH(TYPE, ADD_ONE) EACH(TYPE, SUB_ONE) EACH(TYPE, A_LOAD) EACH(TYPE, A_STORE) EACH(TYPE, A_ADD) EACH(TYPE, A_SUB) EACH(TYPE, A_MIN) \
      EACH(TYPE, A_MAX) EACH(TYPE, A_UMIN) EACH(TYPE, A_UMAX) EACH(TYPE, A_SWAP_IF) EACH(TYPE, A_AND) EACH(TYPE, A_OR) EACH(TYPE, A_XOR) \
    default: change_##TYPE(m, mask, at, x, was, alone, m->op); \
    } \
  }
#define EACH(TYPE, OP) \
  case OP: \
    if (alone) change_##TYPE(m, mask, at, x, was, true, OP); \
    else change_##TYPE(m, mask, at, x, was, false, OP); \
    break;
AFTER(u32, i32) AFTER(u64, i64)
#undef EACH
#undef AFTER

INLINE bool atomics(struct card *c, struct thread *t, struct step *s, u32 mask, enum to where) {
  struct sending *const m = s->sending;
  struct found f;
  for (u32 r = 0; r < m->rows; r++) {
    const u32 lanes = mask >> 16 * r & 0xffff;
    if (lanes == 0) continue;
    // (Memory that's only read may be mapped so.)
    if (!(m->op == A_LOAD ? find(c, t, m, lanes, r, &f, where, TO_READ_ONE) : find(c, t, m, lanes, r, &f, where, TO_CHANGE))) return eu_send(c, t, s, mask);
  }
  // (What comes back may lie where the data does.)
  _Alignas(64) u8 data[2 * LANES * 8], was[LANES * 8];
  memcpy(data, registers(t) + m->data, 2 * m->step);
  const bool floats = m->op >= A_FADD && m->op <= A_FSWAP_IF, alone = where == BYTES;
  const u32 modes = floats ? eu_enter(CR_KEEP_F, false) : 0;
  if (m->size == 4) change_some_u32(m, mask, f.at, (const u32 *)(const void *)data, (u32 *)(void *)was, alone);
  else change_some_u64(m, mask, f.at, (const u64 *)(const void *)data, (u64 *)(void *)was, alone);
  if (floats) eu_leave(modes);
  if (m->to != ONES)
    for (u32 left = mask; left != 0; left &= left - 1) {
      const u32 n = (u32)__builtin_ctz(left);
      if (m->size == 4) memcpy(registers(t) + m->to + n * 4, was + n * 4, 4);
      else memcpy(registers(t) + m->to + n * 8, was + n * 8, 8);
    }
  return true;
}

// ------------------------------------------------------------------- blocks

/** Numbers one after the other, for one lane: 4 to 512 bytes. */
INLINE void copy_block(u8 *to, const u8 *from, u32 n) {
  for (; n >= 32; to += 32, from += 32, n -= 32) memcpy(to, from, 32);
  for (; n >= 8; to += 8, from += 8, n -= 8) memcpy(to, from, 8);
  if (n != 0) memcpy(to, from, 4);
}
INLINE bool block(struct card *c, struct thread *t, struct step *s, bool wide, bool write) {
  struct sending *const m = s->sending;
  u8 *const reg = registers(t) + (write ? m->data : m->to);
  const u32 n = m->span;
  u64 at = 0;
  memcpy(&at, registers(t) + m->addresses, wide ? 8 : 4);
  at += (u64)m->more;
  if (!wide) at = (u32)at;
  struct place to;
  if (UNLIKELY(!place_of(c, t, m, m->sfid != TO_UGM ? BYTES : wide ? MEMORY : SURFACE, &to))) return eu_send(c, t, s, 1);
  if (m->sfid == TO_SLM) at &= 0xffffff;
  // In a buffer it's the place in that that has to be a multiple of a number's size, or else the address itself.
  if (wide) at += to.at - (u64)m->more;
  else if (UNLIKELY(n > to.size || at > to.size - n)) return eu_send(c, t, s, 1);
  if (UNLIKELY(((at + (m->stateless && !wide ? to.at : 0)) & (m->size - 1u)) != 0)) return eu_send(c, t, s, 1);
  if (!wide) at += to.at;
  u8 *p = (u8 *)at;
  if (m->sfid == TO_UGM) {
    p = page_there(c, t, at, write);
    if (UNLIKELY(p == NULL)) return eu_send(c, t, s, 1);
    p += at % PAGE;
    const u32 part = PAGE - (u32)(at % PAGE);
    if (UNLIKELY(part < n)) {
      u8 *const q = page_there(c, t, at + part, write);
      if (q == NULL) return eu_send(c, t, s, 1);
      memcpy(write ? p : reg, write ? reg : p, part);
      memcpy(write ? q : reg + part, write ? reg + part : q, n - part);
      return true;
    }
  }
  if (write) copy_block(p, reg, n);
  else copy_block(reg, p, n);
  return true;
}

// -------------------------------------------------------- which of them it is

/**
 * One to four numbers of 32 bits, if all lanes ask for the same ones: that's half of what rays ask for, or more, as those next to each other go
 * the same way through a tree. false: they don't, or it isn't that easy, and nothing was done.
 */
INLINE bool load_same(struct card *c, struct thread *t, struct sending *m, u32 mask, enum to where, u32 many) {
  const u8 *const from = registers(t) + m->addresses;
  const u32 one = (u32)__builtin_ctz(mask), first = ((const u32 *)(const void *)from)[one];
  const u64 far = where == MEMORY ? ((const u64 *)(const void *)from)[one] : 0;
  uints on[2];
  for (u32 r = 0; r < m->rows; r++) {
    on[r] = lanes32(mask >> 16 * r & 0xffff);
    if (where == MEMORY ? any_bit((*(const ulongs *)(const void *)(from + 128 * r) ^ far) & lanes64(mask >> 16 * r & 0xffff))
                        : any_bit32((*(const uints *)(const void *)(from + 64 * r) ^ first) & on[r]))
      return false;
  }
  struct place to;
  if (UNLIKELY(!place_of(c, t, m, where, &to))) return false;
  const u32 span = 4 * many;
  u32 in = first + (u32)m->more;
  if (where == BYTES && m->sfid == TO_SLM) in &= 0xffffff;
  if (where != MEMORY && UNLIKELY(to.size < span || in > to.size - span)) return false;
  // (Of the host's memory only if it's bytes that are here.)
  const u64 va = to.at + (where == MEMORY ? far : in);
  const u8 *p = (const u8 *)va;
  if (where != BYTES) {
    const u8 *const page = page_there(c, t, va, false);
    if (UNLIKELY(page == NULL || va % PAGE + span > PAGE)) return false;
    p = page + va % PAGE;
  }
  // (All of it is read before any is written.)
  uints numbers[4];
  for (u32 k = 0; k < many; k++) numbers[k] = (uints){0} + ((const one32 *)(const void *)p)[k];
  for (u32 r = 0; r < m->rows; r++)
    for (u32 k = 0; k < many; k++) put(registers(t) + m->to + k * m->step + 64 * r, numbers[k], mask >> 16 * r & 0xffff, on[r]);
  return true;
}

/** Up to so many lanes are done one after the other: about where that's as quick. */
enum { ONE_BY_ONE = 4 };
/** (Those that move numbers share these, so that not too much code is in use at once.) */
#define FIND(NAME, WHERE, WHY) \
  static __attribute__((noinline)) bool find_##NAME(struct card *c, struct thread *t, struct sending *m, u32 lanes, u32 r, struct found *f) { \
    return find(c, t, m, lanes, r, f, WHERE, WHY); \
  } \
  static __attribute__((noinline)) bool find_few_##NAME(struct card *c, struct thread *t, struct sending *m, u32 mask, struct found *f) { \
    return find_few(c, t, m, mask, f, WHERE, WHY); \
  }
FIND(to_read_far, MEMORY, TO_READ) FIND(to_read_near, SURFACE, TO_READ) FIND(to_read_here, BYTES, TO_READ)
FIND(to_write_far, MEMORY, TO_WRITE) FIND(to_write_near, SURFACE, TO_WRITE) FIND(to_write_here, BYTES, TO_WRITE)
typedef bool find_fn(struct card *c, struct thread *t, struct sending *m, u32 lanes, u32 r, struct found *f);
typedef bool find_few_fn(struct card *c, struct thread *t, struct sending *m, u32 mask, struct found *f);
static find_fn *const MANY[3][2] = {{find_to_read_far, find_to_write_far}, {find_to_read_near, find_to_write_near}, {find_to_read_here, find_to_write_here}};
static find_few_fn *const SOME[3][2] = {{find_few_to_read_far, find_few_to_write_far}, {find_few_to_read_near, find_few_to_write_near},
                                        {find_few_to_read_here, find_few_to_write_here}};
INLINE bool carry_out(struct card *c, struct thread *t, struct step *s, u32 mask, enum to where, bool write, u32 size, u32 room, u32 many) {
  struct sending *const m = s->sending;
  if (!write && size == 4 && many != 0 && load_same(c, t, m, mask, where, many)) return true;
  u8 *const reg = registers(t);
  struct found f;
  u8 *const *const at = f.at;
  const bool few = __builtin_popcount(mask) <= ONE_BY_ONE;
  if (few) {
    if (UNLIKELY(!SOME[where][write](c, t, m, mask, &f))) return eu_send(c, t, s, mask);
  } else {
    if ((mask & 0xffff) != 0 && UNLIKELY(!MANY[where][write](c, t, m, mask & 0xffff, 0, &f))) return eu_send(c, t, s, mask);
    if (mask >> 16 != 0 && UNLIKELY(!MANY[where][write](c, t, m, mask >> 16, 1, &f))) return eu_send(c, t, s, mask);
  }
  if (few || many == 0 || size != 4) (write ? store_any : load_any)(reg, m, mask, at, size, room, many == 0 ? m->many : many);
  else if (write) store_32(reg, m, mask, at, many);
  else load_32(reg, m, mask, at, many);
  return true;
}
#define MESSAGE(NAME, ...) \
  static bool NAME(struct card *c, struct thread *t, struct step *s, u32 mask) { return carry_out(c, t, s, mask, __VA_ARGS__); }
/** By what it's to: of one to four numbers of 32 bits, and any other number of each size. */
#define MESSAGES(NAME, WHERE, WRITE) \
  MESSAGE(NAME##_1, WHERE, WRITE, 4, 4, 1) MESSAGE(NAME##_2, WHERE, WRITE, 4, 4, 2) \
  MESSAGE(NAME##_3, WHERE, WRITE, 4, 4, 3) MESSAGE(NAME##_4, WHERE, WRITE, 4, 4, 4) \
  MESSAGE(NAME##_32, WHERE, WRITE, 4, 4, 0) MESSAGE(NAME##_64, WHERE, WRITE, 8, 8, 0) \
  MESSAGE(NAME##_16, WHERE, WRITE, 2, 2, 0) MESSAGE(NAME##_8, WHERE, WRITE, 1, 1, 0) \
  MESSAGE(NAME##_16_32, WHERE, WRITE, 2, 4, 0) MESSAGE(NAME##_8_32, WHERE, WRITE, 1, 4, 0) \
  static send_fn *const NAME[] = {NAME##_1, NAME##_2, NAME##_3, NAME##_4, NAME##_32, NAME##_64, NAME##_16, NAME##_8, NAME##_16_32, NAME##_8_32};
MESSAGES(load_far, MEMORY, false) MESSAGES(store_far, MEMORY, true)
MESSAGES(load_near, SURFACE, false) MESSAGES(store_near, SURFACE, true)
MESSAGES(load_here, BYTES, false) MESSAGES(store_here, BYTES, true)

#define ONE_KIND(NAME, HOW, ...) \
  static bool NAME(struct card *c, struct thread *t, struct step *s, u32 mask) { return HOW(c, t, s, __VA_ARGS__); }
ONE_KIND(atomics_far, atomics, mask, MEMORY) ONE_KIND(atomics_in, atomics, mask, SURFACE) ONE_KIND(atomics_here, atomics, mask, BYTES)
ONE_KIND(load_block, block, false, false) ONE_KIND(load_block_far, block, true, false)
ONE_KIND(store_block, block, false, true) ONE_KIND(store_block_far, block, true, true)

send_fn *THIS_MEMORY(const struct sending *m) {
  const bool write = m->op == STORE || m->op == STORE_SOME;
  if (m->block) return m->wide ? (write ? store_block_far : load_block_far) : write ? store_block : load_block;
  if (m->op >= ADD_ONE) return m->sfid != TO_UGM ? atomics_here : m->wide ? atomics_far : atomics_in;
  send_fn *const *const all = m->sfid != TO_UGM ? (write ? store_here : load_here) : m->wide ? (write ? store_far : load_far) : write ? store_near : load_near;
  if (m->size == 4) return all[m->many <= 4 ? m->many - 1 : 4];
  return all[m->size == 8 ? 5 : m->room == 4 ? (m->size == 2 ? 8 : 9) : m->size == 2 ? 6 : 7];
}
