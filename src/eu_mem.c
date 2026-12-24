// Messages to memory: to UGM (memory by the context's addresses, buffers and
// scratch memory), SLM (memory that a group shares) and the URB, which on Xe2
// all have the same form, that of the load/store unit (LSC). What a
// descriptor's bits say is from Mesa's gen_enums.h and gen_encoding.cpp
// (gen_lsc_desc_decode), how registers are filled from brw_eu.h
// (brw_lsc_msg_addr_len), surfaces from isl_surface_state.c. Messages to
// images (TGM) are the renderer's.
#include "eu.h"
#include "eu_float.h"
#include <string.h>

/** Operations. */
enum {
  LOAD,
  LOAD_SOME = 2,
  LOAD_BLOCK,
  STORE,
  STORE_SOME = 6,
  STORE_BLOCK,
  ADD_ONE,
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
/** How an address is told: all of it, in a surface by its state's place, or by a slot of the binding table. */
enum { FLAT, BINDLESS, STATE_AT, SLOT };
/** The slot of a binding table that is none. */
enum { STATELESS = 255 };

/** A buffer, or scratch memory. */
struct place {
  /** Where its first byte is, and how many there are; bytes of them that count, if they're this thread's part of more. */
  u64 at, size;
  bool there;
};

// (All of this is the host's thread's own: several are in here at once.)
enum { REMEMBERED = 64, STATES = 16 };
struct memory_seen {
  /** By their numbers, + 1: for reading, for writing. */
  struct {
    u64 page;
    u8 *at;
  } pages[2][REMEMBERED];
  struct {
    u64 state;
    u32 number;
    struct place place;
  } places[STATES];
};
static _Thread_local struct memory_seen seen;
void eu_memory_forget(void) { memset(&seen, 0, sizeof seen); }

/** One message, while it's done. */
struct access {
  struct card *c;
  struct thread *t;
  struct step *s;
  const struct message *m;
  /** The memory it's to: bytes that are here (SLM, the URB), or a place in the context's memory. */
  u8 *bytes;
  bool flat;
  /** What's added to each address. */
  u64 base;
  struct place place;
};

static bool fault(const struct access *a, u64 va, bool write) {
  a->t->faulted = true;
  a->t->fault = va;
  a->t->writing = write;
  eu_say(a->c, a->t, a->s, WRONG, "it %s 0x%llx, where nothing is mapped%s: a page fault, for which the context is banned",
         write ? "writes to" : "reads", (unsigned long long)va, write ? ", or not to be written" : "");
  return false;
}
/** The byte that's at va, whose page has all that's asked for. */
static u8 *find(const struct access *a, u64 va, bool write) {
  const u64 page = va / PAGE;
  const u32 n = (u32)(page ^ page >> 6) % REMEMBERED;
  if (seen.pages[write][n].page == page + 1) return seen.pages[write][n].at + va % PAGE;
  u64 left;
  u32 pat;
  u8 *const at = space_at(a->c, &a->t->job->space, page * PAGE, &left, &pat, write, a->t->job->who);
  if (at == NULL || left < PAGE) return NULL;
  seen.pages[write][n].page = page + 1;
  seen.pages[write][n].at = at;
  return at + va % PAGE;
}
/** n bytes from or to memory, 8 at most, at `at` of what the message is to. false: a fault. */
static bool copy(const struct access *a, u64 at, void *reg, u32 n, bool write) {
  if (a->bytes != NULL) {
    // Beyond the end of shared memory nothing is read, and nothing written.
    if (at + n > a->place.size || at + n < at) {
      eu_say(a->c, a->t, a->s, WRONG, "%s 0x%llx, which is beyond %s: it has %llu bytes", write ? "it writes to" : "it reads",
             (unsigned long long)at, a->m->sfid == TO_SLM ? "the group's shared memory" : "the URB", (unsigned long long)a->place.size);
      if (!write) memset(reg, 0, n);
      return true;
    }
    if (write) memcpy(a->bytes + at, reg, n);
    else memcpy(reg, a->bytes + at, n);
    return true;
  }
  if (!a->flat) {
    // Buffers know how large they are: so do their readers rely on it (robustBufferAccess).
    if (!a->place.there || at + n > a->place.size || at + n < at) {
      if (!write) memset(reg, 0, n);
      return true;
    }
    at += a->place.at;
  }
  for (u32 done = 0; done < n;) {
    const u64 va = at + done;
    u32 part = n - done;
    if (part > PAGE - va % PAGE) part = (u32)(PAGE - va % PAGE);
    u8 *const p = find(a, va, write);
    if (p == NULL) return fault(a, va, write);
    if (write) memcpy(p, (u8 *)reg + done, part);
    else memcpy((u8 *)reg + done, p, part);
    done += part;
  }
  return true;
}

/** Reads a surface's state: a buffer, scratch memory (of which each thread has a part), or nothing. */
static bool read_place(struct access *a, u64 state) {
  const u32 n = (u32)(state / 64) % STATES;
  if (seen.places[n].state == state + 1 && seen.places[n].number == a->t->number) {
    a->place = seen.places[n].place;
    return true;
  }
  u32 w[16];
  u64 at = 0;
  if (!space_read(a->c, &a->t->job->space, state, w, sizeof w, a->t->job->who, &at)) return fault(a, at, false);
  const u32 type = w[0] >> 29, pitch = (w[3] & 0x3ffff) + 1;
  const u64 base = (w[8] | (u64)w[9] << 32) & 0xffffffffffffull;
  // (Elements less one: 7 bits, 14 and 11 of them.)
  const u64 elements = 1 + ((w[2] & 0x7f) | (u64)(w[2] >> 16 & 0x3fff) << 7 | (u64)(w[3] >> 21) << 21);
  struct place p = {0};
  switch (type) {
  case 4: p = (struct place){base, elements * pitch, true}; break;
  case 6: p = (struct place){base + (u64)a->t->number * pitch, pitch, true}; break;
  case 7: break;
  default:
    eu_say(a->c, a->t, a->s, WRONG, "the surface's state at 0x%llx is of type %u, not of a buffer (4): UGM can't go to it", (unsigned long long)state, type);
  }
  a->place = p;
  seen.places[n].state = state + 1;
  seen.places[n].number = a->t->number;
  seen.places[n].place = p;
  return true;
}

static i64 signed_bits(u32 v, u32 bits) { return (i32)(v << (32 - bits)) >> (32 - bits); }

// ------------------------------------------------------------------ atomics

static u64 as_type(double d, float f, u32 size) {
  u64 v = 0;
  if (size == 8) memcpy(&v, &d, 8);
  else if (size == 4) memcpy(&v, &f, 4);
  else v = to_half(f, 0);
  return v;
}
/** What's in memory then. */
static u64 atomic(u32 op, u64 was, u64 x, u64 y, u32 size) {
  const u32 up = 64 - 8 * size;
  const i64 a = (i64)(was << up) >> up, b = (i64)(x << up) >> up;
  const u64 mask = ~0ull >> up;
  float f = 0, g = 0, h = 0;
  double d = 0, e = 0, k = 0;
  if (op >= A_FADD && op <= A_FSWAP_IF) {
    if (size == 8) {
      memcpy(&d, &was, 8);
      memcpy(&e, &x, 8);
      memcpy(&k, &y, 8);
    } else if (size == 4) {
      f = from_bits((u32)was);
      g = from_bits((u32)x);
      h = from_bits((u32)y);
    } else {
      f = from_half((u32)was);
      g = from_half((u32)x);
      h = from_half((u32)y);
    }
  }
  switch (op) {
  case ADD_ONE: return was + 1;
  case SUB_ONE: return was - 1;
  case A_LOAD: return was;
  case A_STORE: return x;
  case A_ADD: return was + x;
  case A_SUB: return was - x;
  case A_MIN: return a < b ? was : x;
  case A_MAX: return a > b ? was : x;
  case A_UMIN: return (was & mask) < (x & mask) ? was : x;
  case A_UMAX: return (was & mask) > (x & mask) ? was : x;
  case A_SWAP_IF: return (was & mask) == (x & mask) ? y : was;
  case A_AND: return was & x;
  case A_OR: return was | x;
  case A_XOR: return was ^ x;
  case A_FADD: return as_type(d + e, f + g, size);
  case A_FSUB: return as_type(d - e, f - g, size);
  // (The number, if the other is none.)
  case A_FMIN: return (size == 8 ? d < e || e != e : f < g || g != g) ? was : x;
  case A_FMAX: return (size == 8 ? d > e || e != e : f > g || g != g) ? was : x;
  case A_FSWAP_IF: return (size == 8 ? d == e : f == g) ? y : was;
  }
  (void)k;
  (void)h;
  return was;
}

// ------------------------------------------------------------ blocks of rows

static u32 power(u32 n) {
  u32 p = 1;
  while (p < n) p *= 2;
  return p;
}
/**
 * A rectangle of a picture in memory that nothing but the message describes: its header has the address, width in bytes, height and pitch
 * (all less one), where the block is, and its size (less one). In registers each row is made as long as a power of two.
 */
static bool block(struct access *a, bool write) {
  const struct message *const m = a->m;
  u32 h[8];
  memcpy(h, m->from[0], sizeof h);
  const u32 size = 1u << (m->descriptor >> 9 & 7);
  const bool turned = m->descriptor >> 15 & 1, packed = m->descriptor >> 7 & 1;
  if (size > 8 || (m->descriptor >> 29 & 3) != FLAT || (write && (turned || packed)) || (turned && size != 4)) {
    eu_say(a->c, a->t, a->s, WRONG, "there's no such block of rows: 8 to 64 bits, by a flat address, turned over only of 32 and only read");
    return true;
  }
  const u64 base = h[0] | (u64)h[1] << 32, pitch = (u64)h[4] + 1;
  const i64 width = (i64)h[2] + 1, height = (i64)h[3] + 1;
  const i64 x = (i32)h[5] + signed_bits(m->extended >> 12 & 1023, 10), y = (i32)h[6] + signed_bits(m->extended >> 22, 10);
  const u32 across = (h[7] & 255) + 1, down = (h[7] >> 8 & 255) + 1, many = write ? 1 : (h[7] >> 16 & 15) + 1;
  const u8 *const from = m->from[1];
  const u32 room = write ? m->from_grfs[1] * 64 : m->to_grfs * 64;
  // How rows are laid out: as they are; columns first; or 4 rows (of bytes) or 2 (of words) taken together.
  const u32 together = packed ? 4 / (size > 4 ? 4 : size) : 1;
  const u32 row = turned ? power(down * size) : packed ? power(across) * 4 : power(across * size);
  const u32 rows = turned ? across : (down + together - 1) / together;
  const u32 each = (row * rows + 63) / 64 * 64;
  if (each * many > room) {
    eu_say(a->c, a->t, a->s, WRONG, "a block of %u by %u, %u times, needs %u registers, and it has %u", across, down, many, each * many / 64, room / 64);
    return true;
  }
  if (base % 64 != 0) eu_say(a->c, a->t, a->s, WRONG, "the address of a block's picture has to be a multiple of 64: 0x%llx", (unsigned long long)base);
  a->flat = true;
  if (!write && m->to != NULL) memset(m->to, 0, each * many);
  for (u32 n = 0; n < many; n++)
    for (u32 v = 0; v < down; v++)
      for (u32 u = 0; u < across; u++) {
        const i64 px = (x + n * across + u) * size, py = y + v;
        if (px < 0 || px + size > width || py < 0 || py >= height) continue;
        const u32 at = n * each + (turned ? u * row + v * size : packed ? v / together * row + u * 4 + v % together * size : v * row + u * size);
        if (!copy(a, base + (u64)py * pitch + (u64)px, write ? (u8 *)from + at : m->to + at, size, write)) return false;
      }
  return true;
}

// ----------------------------------------------------------------- messages

/** One number for each lane in mask, between memory (from[n] bytes on from at) and registers, where it's room bytes. */
static inline __attribute__((always_inline)) void row(u8 *at, const u32 *from, u8 *reg, u32 mask, u32 size, u32 room, bool write) {
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    if (write) memcpy(at + from[n], reg + n * room, size);
    else {
      u64 x = 0;
      memcpy(&x, at + from[n], size);
      memcpy(reg + n * room, &x, room);
    }
  }
}
/**
 * What most messages are: numbers for each lane that all lie in one page, so that it's looked for only once. at is where each lane's
 * begin, which are the numbers of a vector there are (bits of some), and how they lie in registers, a row every step bytes.
 */
static bool in_a_page(const struct access *a, const u64 *at, u32 some, u32 size, u32 room, u32 step, bool write) {
  const u32 mask = a->m->lanes, first = (u32)__builtin_ctz(mask), all = a->m->width == 32 ? ONES : BIT(a->m->width) - 1;
  u64 low = at[first], high = low;
  bool next = mask == all && size == 4 && room == 4;
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    low = at[n] < low ? at[n] : low;
    high = at[n] > high ? at[n] : high;
    next &= at[n] == at[first] + 4ull * n;
  }
  high += (32u - (u32)__builtin_clz(some)) * size;
  u8 *p;
  if (high < low || high - low > PAGE) return false;
  if (a->bytes != NULL) {
    if (high > a->place.size) return false;
    p = a->bytes + low;
  } else {
    if (!a->flat && (!a->place.there || high > a->place.size)) return false;
    const u64 va = low + (a->flat ? 0 : a->place.at);
    if (va / PAGE != (va + (high - low) - 1) / PAGE) return false;
    p = find(a, va, write);
    if (p == NULL) return false;
  }
  u32 from[LANES];
  for (u32 m = mask; m != 0; m &= m - 1) from[__builtin_ctz(m)] = (u32)(at[__builtin_ctz(m)] - low);
  // (An answer may lie where the addresses do: they have been read.)
  u8 *reg = write ? (u8 *)a->m->from[1] : a->m->to;
  for (u32 s = some; s != 0; s &= s - 1, reg += step) {
    u8 *const q = p + (u32)__builtin_ctz(s) * size;
    if (next && write) memcpy(q, reg, 4 * a->m->width);
    else if (next) memcpy(reg, q, 4 * a->m->width);
    else if (size == 4) row(q, from, reg, mask, 4, 4, write);
    else if (size == 8) row(q, from, reg, mask, 8, 8, write);
    else if (size == 2 && room == 4) row(q, from, reg, mask, 2, 4, write);
    else if (size == 1 && room == 4) row(q, from, reg, mask, 1, 4, write);
    else if (size == 2) row(q, from, reg, mask, 2, 2, write);
    else row(q, from, reg, mask, 1, 1, write);
  }
  return true;
}

bool eu_memory(struct card *c, struct thread *t, struct step *s, const struct message *m) {
  struct access a = {.c = c, .t = t, .s = s, .m = m};
  const u32 d = m->descriptor, op = d & 63, sfid = m->sfid;
  if (op == FENCE) return true;
  if (op > A_XOR || op == 1 || op == 5) {
    eu_say(c, t, s, WRONG, "memory has no operation %u", op);
    return true;
  }
  const bool write = op == STORE || op == STORE_SOME || op == STORE_BLOCK;
  if (op == LOAD_BLOCK || op == STORE_BLOCK) {
    if (sfid != TO_UGM) {
      eu_say(c, t, s, WRONG, "only UGM has blocks of rows");
      return true;
    }
    return block(&a, write);
  }
  const bool atomics = op >= ADD_ONE, some = op == LOAD_SOME || op == STORE_SOME;
  const u32 how = d >> 29 & 3, wide = d >> 7 & 3;

  // What it's to, and what's added to each address.
  i64 more = 0;
  if (how == FLAT) more = signed_bits(m->extended >> 12, 20);
  if (sfid == TO_SLM || sfid == TO_URB) {
    a.bytes = sfid == TO_SLM ? t->slm : t->urb_bytes;
    a.place.size = sfid == TO_SLM ? t->slm_bytes : t->urb_size;
    if (a.bytes == NULL) {
      eu_say(c, t, s, WRONG, sfid == TO_SLM ? "its group has no shared memory (INTERFACE_DESCRIPTOR_DATA, Shared Local Memory Size)" : "there's no URB");
      return true;
    }
    if (how != FLAT) eu_say(c, t, s, WRONG, "shared memory and the URB have no surfaces: the address has to be flat");
  } else if (how == FLAT) a.flat = true;
  else {
    u64 state = 0;
    if (how == SLOT && m->extended >> 24 == STATELESS) {
      // (Intel's compiler asks for its arguments so.)
      a.flat = true;
      a.base = t->general;
    } else if (how == SLOT) {
      more = signed_bits(m->extended >> 12 & 4095, 12);
      u32 entry;
      u64 at = t->binding_table + 4ull * (m->extended >> 24);
      if (!space_read(c, &t->job->space, at, &entry, 4, t->job->who, &at)) return fault(&a, at, false);
      state = t->surfaces + (entry & ~63u);
    } else {
      // Bits 16:4 and 3:0 of it are in different places: lsc_ss_base_offset_from_imm_extra().
      more = signed_bits((m->extra >> 19) << 4 | (m->extra >> 12 & 15), 17);
      state = (how == STATE_AT ? t->surfaces : t->bindless) + (m->extended & ~63u);
    }
    if (!a.flat && !read_place(&a, state)) return false;
  }

  // Its numbers: how large in memory and in registers, which of a vector, and how they lie.
  static const u8 IN_MEMORY[8] = {1, 2, 4, 8, 1, 2, 2, 0}, IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0};
  static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
  const u32 kind = d >> 9 & 7, size = IN_MEMORY[kind], room = IN_REGISTERS[kind];
  if (size == 0 || wide == 0) {
    eu_say(c, t, s, WRONG, "there are no such numbers, or addresses (descriptor bits 11:9 and 8:7)");
    return true;
  }
  const bool turned = !some && (d >> 15 & 1);
  const u32 mask = some ? d >> 12 & 15 : 0, many = some ? (u32)__builtin_popcount(mask) : NUMBERS[d >> 12 & 7];
  const u32 address = 1u << wide, lanes = m->width;
  if (turned && lanes != 1) {
    eu_say(c, t, s, WRONG, "a block of numbers one after the other is for one lane");
    return true;
  }
  if (turned && size < 4) eu_say(c, t, s, WRONG, "a block is of 32 or 64 bits");
  if (!turned && many > 8) {
    eu_say(c, t, s, WRONG, "a vector for each lane has 8 numbers at most");
    return true;
  }
  // Registers that a number for each lane takes: as for 16 lanes, or for 32. Mesa counts by the lanes there are if they're
  // fewer (lsc_msg_addr_len()), so that 8 of 64 bits are one register: that's so here, too, if the message is no longer than that.
  u32 slots = lanes > 16 ? 32 : 16, step, addresses, total, given;
  for (;; slots = 8) {
    step = turned ? 0 : (slots * room + 63) / 64 * 64;
    addresses = turned ? 1 : (slots * address + 63) / 64;
    total = turned ? (many * room + 63) / 64 : many * step / 64;
    given = atomics ? (op == A_SWAP_IF || op == A_FSWAP_IF ? 2 : op == ADD_ONE || op == SUB_ONE || op == A_LOAD ? 0 : 1) * step / 64 : write ? total : 0;
    if (lanes > 8 || turned || slots == 8) break;
    if (m->from_grfs[0] >= addresses && m->from_grfs[1] >= given && (write || m->to == NULL || m->to_grfs >= total)) break;
  }
  if (m->from_grfs[0] < addresses) {
    eu_say(c, t, s, WRONG, "%u registers of addresses, where %u are needed", m->from_grfs[0], addresses);
    return false;
  }
  if (m->from_grfs[1] < given) {
    eu_say(c, t, s, WRONG, "%u registers of data, where %u are needed", m->from_grfs[1], given);
    return false;
  }
  if (!write && m->to != NULL && m->to_grfs < total) {
    eu_say(c, t, s, WRONG, "%u registers for what comes back, which is %u", m->to_grfs, total);
    return false;
  }

  u64 places[LANES];
  for (u32 n = 0; n < lanes; n++) {
    u64 at = 0;
    if (address == 8) memcpy(&at, m->from[0] + n * 8, 8);
    else if (address == 4) memcpy(&at, m->from[0] + n * 4, 4);
    else memcpy(&at, m->from[0] + n * 2, 2);
    at = a.flat && address < 8 ? (u32)(at + (u64)more) : at + (u64)more;
    if (a.flat) at = (at + a.base) & 0xffffffffffffull;
    else if (address == 4) at = (u32)at;
    // (Intel's compiler sets bit 28 of addresses of shared memory, so that none is 0, and counts on that being left out. What of the
    // bits between isn't known.)
    if (sfid == TO_SLM) at &= 0xffffff;
    places[n] = at;
  }
  if (m->lanes == 0 || many == 0 || (!write && !atomics && m->to == NULL)) return true;
  if (!atomics && !turned && kind != 6 && in_a_page(&a, places, some ? mask : BIT(many) - 1, size, room, step, write)) return true;

  u8 answer[8 * 4 * 64 * 2];
  for (u32 n = 0; n < lanes; n++) {
    if (!(m->lanes >> n & 1)) continue;
    u64 at = places[n];
    // (Of lanes any address will do: Intel's compiler makes one word of two bytes, wherever they are.)
    if (at % size != 0 && (turned || atomics)) {
      eu_say(c, t, s, WRONG, "address 0x%llx isn't a multiple of %u, as it has to be for %s", (unsigned long long)at, size,
             atomics ? "atomics" : "a block");
      at -= at % size;
    }
    if (atomics) {
      u64 was = 0, x = 0, y = 0;
      const u32 bytes = room < 4 ? room : size;
      if (given > 0) memcpy(&x, m->from[1] + n * room, bytes);
      if (given * 64 > step) memcpy(&y, m->from[1] + step + n * room, bytes);
      bool good = true;
      // Several of the host's threads may want the same number.
      u8 *here = NULL;
      if (a.bytes != NULL) here = at + size <= a.place.size ? a.bytes + at : NULL;
      else if (a.flat || (a.place.there && at + size <= a.place.size)) {
        here = find(&a, at + (a.flat ? 0 : a.place.at), op != A_LOAD);
        good = here != NULL;
        if (!good) return fault(&a, at + (a.flat ? 0 : a.place.at), op != A_LOAD);
      }
      if (here != NULL) switch (size) {
        case 1: break;
        case 2: {
          u16 old = __atomic_load_n((u16 *)here, __ATOMIC_SEQ_CST);
          while (!__atomic_compare_exchange_n((u16 *)here, &old, (u16)atomic(op, old, x, y, 2), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
          was = old;
          break;
        }
        case 4: {
          u32 old = __atomic_load_n((u32 *)here, __ATOMIC_SEQ_CST);
          while (!__atomic_compare_exchange_n((u32 *)here, &old, (u32)atomic(op, old, x, y, 4), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
          was = old;
          break;
        }
        case 8: {
          u64 old = __atomic_load_n((u64 *)here, __ATOMIC_SEQ_CST);
          while (!__atomic_compare_exchange_n((u64 *)here, &old, atomic(op, old, x, y, 8), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
          was = old;
          break;
        }
        }
      if (m->to != NULL) memcpy(m->to + n * room, &was, room);
      continue;
    }
    if (turned && size == room) {
      // (Read first, written then: an answer may lie where the address does.)
      if (write) return a.flat || a.bytes != NULL || a.place.there ? copy(&a, at, (u8 *)m->from[1], many * size, true) : true;
      if (m->to == NULL) return true;
      if (!a.flat && at + many * size > a.place.size && at < a.place.size) {
        // Part of it is beyond the end: that's 0.
        memset(answer, 0, many * size);
        const u32 there = (u32)(a.place.size - at);
        if (!copy(&a, at, answer, there, false)) return false;
      } else if (!copy(&a, at, answer, many * size, false)) return false;
      memcpy(m->to, answer, many * size);
      return true;
    }
    u32 k = 0;
    for (u32 v = 0; v < (some ? 4 : many); v++) {
      if (some && !(mask >> v & 1)) continue;
      const u32 reg = turned ? k * room : k * step + n * room;
      k++;
      u64 x = 0;
      if (write) {
        memcpy(&x, m->from[1] + reg, room);
        if (kind == 6) x >>= 16;
        if (!copy(&a, at + v * size, &x, size, true)) return false;
      } else {
        if (!copy(&a, at + v * size, &x, size, false)) return false;
        if (kind == 6) x <<= 16;
        memcpy(answer + reg, &x, room);
      }
    }
  }
  if (!write && !atomics && m->to != NULL)
    // (Lanes that don't run keep what they have.)
    for (u32 k = 0; k < many; k++)
      for (u32 n = 0; n < lanes; n++)
        if (m->lanes >> n & 1) memcpy(m->to + (turned ? k * room : k * step + n * room), answer + (turned ? k * room : k * step + n * room), room);
  return true;
}

void eu_memory_ready(struct step *s, u32 grfs) {}
