// Messages to memory: to UGM (memory by the context's addresses, buffers and
// scratch memory), SLM (memory that a group shares) and the URB, which on Xe2
// all have the same form, that of the load/store unit (LSC). What a
// descriptor's bits say is from Mesa's gen_enums.h and gen_encoding.cpp
// (gen_lsc_desc_decode), how registers are filled from brw_eu.h
// (brw_lsc_msg_addr_len), surfaces from isl_surface_state.c. Messages to
// images (TGM) are the renderer's.
//
// All of them can be done here, a lane and a number after the other. For those
// that most are eu_mem_lanes.h has quicker ways, which are chosen when an
// instruction is read (eu_memory_ready()); where one of those finds anything
// odd, before it has changed anything, the message is done here instead.
#include "eu_mem.h"
#include "eu_float.h"
#include <string.h>

_Thread_local struct memory_seen eu_seen;
void eu_memory_forget(void) {
  eu_seen.age++;
  eu_seen.key += ADDRESS_BITS / PAGE + 1;
  if (eu_seen.key == 0) {
    memset(eu_seen.pages, 0, sizeof eu_seen.pages);
    eu_seen.key = ADDRESS_BITS / PAGE + 1;
  }
  for (u32 n = 0; n < PLACES_KEPT; n++) eu_seen.places[n].state = 0;
}
void eu_memory_for(struct card *c, const struct space *s, u64 looks) {
  if (eu_seen.age != 0 && eu_seen.card == c && eu_seen.root == s->root && eu_seen.asid == s->asid && eu_seen.looks == looks) return;
  eu_memory_forget();
  eu_seen.card = c;
  eu_seen.root = s->root;
  eu_seen.asid = s->asid;
  eu_seen.looks = looks;
}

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
/**
 * Looks for the page of a byte by the tables, and keeps it; but one that loses what's written is another each time, and said to be `null`. (It's asked for by
 * the byte that's used first, not by its beginning: what's noted, and told, of compression is of 256 bytes.)
 */
static u8 *look_for(struct card *c, struct thread *t, u64 va, bool write, bool *null) {
  const u64 page = va / PAGE;
  u64 left;
  u32 pat = 0;
  u8 *at = space_at(c, &t->job->space, va, &left, &pat, write, t->job->who);
  *null = write && (pat & NULL_PAGE);
  if (at == NULL || left < PAGE - va % PAGE) return NULL;
  at -= va % PAGE;
  // (A surface may reach beyond all addresses.)
  if (*null || page > ADDRESS_BITS / PAGE) return at;
  struct page_seen *const p = page_seen(page, write);
  p->page = page + eu_seen.key;
  p->at = at;
  return at;
}
u8 *eu_memory_page(struct card *c, struct thread *t, u64 va, bool write) {
  bool null;
  u8 *const at = look_for(c, t, va, write, &null);
  return null ? NULL : at;
}
/** The byte that's at va, whose page has all that's asked for; null: what's written there is lost. */
static u8 *find(const struct access *a, u64 va, bool write, bool *null) {
  const u64 page = va / PAGE;
  const struct page_seen *const p = page_seen(page, write);
  *null = false;
  u8 *const at = page <= ADDRESS_BITS / PAGE && p->page == page + eu_seen.key ? p->at : look_for(a->c, a->t, va, write, null);
  return at == NULL ? NULL : at + va % PAGE;
}
static bool inside(const struct access *a, u64 at, u32 n) { return n <= a->place.size && at <= a->place.size - n; }
/** n bytes from or to memory, 8 at most, at `at` of what the message is to. false: a fault. */
static bool copy(const struct access *a, u64 at, void *reg, u32 n, bool write) {
  if (a->bytes != NULL) {
    // Beyond the end of shared memory nothing is read, and nothing written.
    if (!inside(a, at, n)) {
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
    if (!inside(a, at, n)) {
      if (!write) memset(reg, 0, n);
      return true;
    }
    at += a->place.at;
  }
  for (u32 done = 0; done < n;) {
    const u64 va = at + done;
    u32 part = n - done;
    if (part > PAGE - va % PAGE) part = (u32)(PAGE - va % PAGE);
    bool null;
    u8 *const p = find(a, va, write, &null);
    if (p == NULL) return fault(a, va, write);
    if (write) memcpy(p, (u8 *)reg + done, part);
    else memcpy((u8 *)reg + done, p, part);
    done += part;
  }
  return true;
}

/** Keeps what a surface's state says: a buffer, scratch memory (of which each thread has a part), or nothing. false: it's none of those. */
static bool keep_state(u64 state, const u32 *w) {
  const u32 n = place_kept(state), type = w[0] >> 29, pitch = (w[3] & 0x3ffff) + 1;
  const u64 base = (w[8] | (u64)w[9] << 32) & ADDRESS_BITS;
  // (Elements less one: 7 bits, 14 and 11 of them.)
  const u64 elements = 1 + ((w[2] & 0x7f) | (u64)(w[2] >> 16 & 0x3fff) << 7 | (u64)(w[3] >> 21) << 21);
  if (type != 4 && type != 6 && type != 7) return false;
  eu_seen.places[n].place = type == 4 ? (struct place){base, elements * pitch} : type == 6 ? (struct place){base, pitch} : (struct place){0, 0};
  eu_seen.places[n].each = type == 6 ? pitch : 0;
  eu_seen.places[n].state = state + 1;
  return true;
}
bool eu_memory_state(struct card *c, struct thread *t, u64 state) {
  u32 w[16];
  u64 at;
  return space_read(c, &t->job->space, state, w, sizeof w, t->job->who, &at) && keep_state(state, w);
}
static bool read_place(struct access *a, u64 state) {
  const u32 n = place_kept(state);
  a->place = (struct place){0, 0};
  if (eu_seen.places[n].state != state + 1) {
    u32 w[16];
    u64 at = 0;
    if (!space_read(a->c, &a->t->job->space, state, w, sizeof w, a->t->job->who, &at)) return fault(a, at, false);
    if (!keep_state(state, w)) {
      eu_say(a->c, a->t, a->s, WRONG, "the surface's state at 0x%llx is of type %u, not of a buffer (4): UGM can't go to it", (unsigned long long)state,
             w[0] >> 29);
      return true;
    }
  }
  a->place = eu_seen.places[n].place;
  a->place.at += a->t->number * eu_seen.places[n].each;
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
u64 eu_atomic(u32 op, u64 was, u64 x, u64 y, u32 size) {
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

#define DO_ATOMIC(TYPE) { \
    TYPE old = __atomic_load_n((TYPE *)(void *)here, __ATOMIC_SEQ_CST); \
    while (!__atomic_compare_exchange_n((TYPE *)(void *)here, &old, (TYPE)eu_atomic(op, old, x, y, size), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {} \
    return old; \
  }
/** Several of the host's threads may want the same number. Gives what was there. */
static u64 atomic_at(u8 *here, u32 op, u64 x, u64 y, u32 size) {
  // (Memory that's only read may be mapped so.)
  if (op == A_LOAD) {
    if (size == 2) return __atomic_load_n((u16 *)(void *)here, __ATOMIC_SEQ_CST);
    if (size == 4) return __atomic_load_n((u32 *)(void *)here, __ATOMIC_SEQ_CST);
    return size == 8 ? __atomic_load_n((u64 *)(void *)here, __ATOMIC_SEQ_CST) : 0;
  }
  switch (size) {
  case 2: DO_ATOMIC(u16)
  case 4: DO_ATOMIC(u32)
  case 8: DO_ATOMIC(u64)
  }
  // (Bytes have none.)
  return 0;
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

static const u8 IN_MEMORY[8] = {1, 2, 4, 8, 1, 2, 2, 0}, IN_REGISTERS[8] = {1, 2, 4, 8, 4, 4, 4, 0};
static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
/** How a message lies in registers: bytes from one number of a vector to the next, and registers of addresses, of data, and of what comes back. */
struct shape {
  u32 step, addresses, given, total;
};
/** By the registers it has: of addresses, of data, for what comes back (ONES: nobody wants that). */
static struct shape shape_of(u32 op, bool turned, u32 lanes, u32 room, u32 address, u32 many, u32 from0, u32 from1, u32 to) {
  const bool write = op == STORE || op == STORE_SOME;
  // Registers that a number for each lane takes: as for 16 lanes, or for 32. Mesa counts by the lanes there are if they're
  // fewer (lsc_msg_addr_len()), so that 8 of 64 bits are one register: that's so here, too, if the message is no longer than that.
  for (u32 slots = lanes > 16 ? 32 : 16;; slots = 8) {
    struct shape s = {.step = turned ? 0 : (slots * room + 63) / 64 * 64, .addresses = turned ? 1 : (slots * address + 63) / 64};
    s.total = turned ? (many * room + 63) / 64 : many * s.step / 64;
    if (write) s.given = s.total;
    else if (op >= ADD_ONE) s.given = (op == A_SWAP_IF || op == A_FSWAP_IF ? 2 : op == ADD_ONE || op == SUB_ONE || op == A_LOAD ? 0 : 1) * s.step / 64;
    if (lanes > 8 || turned || slots == 8) return s;
    if (from0 >= s.addresses && from1 >= s.given && (write || to >= s.total)) return s;
  }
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
  const struct shape shape = shape_of(op, turned, lanes, room, address, many, m->from_grfs[0], m->from_grfs[1], m->to == NULL ? ONES : m->to_grfs);
  const u32 step = shape.step, addresses = shape.addresses, given = shape.given, total = shape.total;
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

  // (An answer may lie where the message does: all of that is read first, and the answer written then.)
  u8 answer[8 * 4 * 64 * 2];
  u64 x[LANES] = {0}, y[LANES] = {0};
  for (u32 n = 0; n < lanes && atomics; n++) {
    const u32 bytes = room < 4 ? room : size;
    if (given > 0) memcpy(&x[n], m->from[1] + n * room, bytes);
    if (given * 64 > step) memcpy(&y[n], m->from[1] + step + n * room, bytes);
  }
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
      u64 was = 0;
      u8 *here = NULL;
      if (!a.flat && !inside(&a, at, size)) here = NULL;
      else if (a.bytes != NULL) here = a.bytes + at;
      else {
        u64 va = at + (a.flat ? 0 : a.place.at);
        if (va % size != 0) {
          eu_say(c, t, s, WRONG, "its surface begins at 0x%llx, which isn't a multiple of %u, as it has to be for atomics", (unsigned long long)a.place.at, size);
          va -= va % size;
        }
        bool null;
        here = find(&a, va, op != A_LOAD, &null);
        if (here == NULL) return fault(&a, va, op != A_LOAD);
        // (There's 0, whatever is done with it.)
        if (null) here = NULL;
      }
      if (here != NULL) was = atomic_at(here, op, x[n], y[n], size);
      if (m->to != NULL) memcpy(m->to + n * room, &was, room);
      continue;
    }
    if (turned && size == room) {
      // (Read first, written then: an answer may lie where the address does.)
      if (write) return copy(&a, at, (u8 *)m->from[1], many * size, true);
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
      u64 one = 0;
      if (write) {
        memcpy(&one, m->from[1] + reg, room);
        if (kind == 6) one >>= 16;
        if (!copy(&a, at + v * size, &one, size, true)) return false;
      } else {
        if (!copy(&a, at + v * size, &one, size, false)) return false;
        if (kind == 6) one <<= 16;
        memcpy(answer + reg, &one, room);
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

// ----------------------------------------------------------------- made ready

bool eu_memory_of(const struct inst *i, u32 grfs, struct sending *m) {
  const u32 d = i->descriptor, op = d & 63, sfid = i->function, from0 = d >> 25 & 15, back = d >> 20 & 31, from1 = i->second_length;
  if (i->descriptor_in_a0 || i->ends || (sfid != TO_UGM && sfid != TO_SLM && sfid != TO_URB)) return false;
  // (Registers that aren't there, and whatever else is odd, eu_send() and eu_memory() have something to say of.)
  const struct operand *const a = &i->src[0], *const b = &i->src[1], *const to = &i->dst;
  if (from0 == 0 || a->file != GRF || a->nr + from0 > grfs || (from1 != 0 && (b->file != GRF || b->nr + from1 > grfs)) ||
      (back != 0 && to->file == GRF && to->nr + back > grfs) || (i->extended_in_a0 && !i->bindless))
    return false;
  const bool write = op == STORE || op == STORE_SOME, some = op == LOAD_SOME || op == STORE_SOME, answers = to->file == GRF && back != 0;
  if (op > A_XOR || op == 1 || op == 5 || op == LOAD_BLOCK || op == STORE_BLOCK || (op < STORE && !answers)) return false;
  const u32 how = d >> 29 & 3, kind = d >> 9 & 7, size = IN_MEMORY[kind], room = IN_REGISTERS[kind], address = 1u << (d >> 7 & 3);
  const bool turned = !some && (d >> 15 & 1);
  // (Of a vector its first numbers are asked for, whatever way that's told.)
  const u32 mask = d >> 12 & 15, many = some ? (u32)__builtin_popcount(mask) : NUMBERS[d >> 12 & 7];
  if (many == 0 || (some && mask != BIT(many) - 1) || size == 0 || kind == 6 || address < 4 || (turned ? i->lanes != 1 || size < 4 || size != room : many > 8))
    return false;
  if (op >= ADD_ONE && (turned || size < 4 || size != room || sfid == TO_URB)) return false;
  const struct shape shape = shape_of(op, turned, i->lanes, room, address, many, from0, from1, answers ? back : ONES);
  if (from0 < shape.addresses || from1 < shape.given || (!write && answers && back < shape.total)) return false;

  *m = (struct sending){.addresses = a->nr * GRF_BYTES,
                        .data = from1 != 0 ? b->nr * GRF_BYTES : 0,
                        .to = answers ? to->nr * GRF_BYTES : ONES,
                        .step = shape.step,
                        .rows = i->lanes > 16 ? 2 : 1,
                        .many = (u8)(op >= ADD_ONE ? 1 : many),
                        .size = (u8)size,
                        .room = (u8)room,
                        .op = (u8)op,
                        .how = (u8)how,
                        .sfid = (u8)sfid,
                        .wide = address == 8,
                        .block = turned};
  m->span = m->many * size;
  if (sfid != TO_UGM && (how != FLAT || address != 4)) return false;
  if (how == FLAT || how == SLOT) {
    // (Which slot, or how much to add, is hardly ever in a0.)
    if (i->extended_in_a0) return false;
    m->stateless = how == SLOT && i->extended >> 24 == STATELESS;
    m->state = (i->extended >> 24) * 4;
    m->more = how == FLAT ? signed_bits(i->extended >> 12, 20) : m->stateless ? 0 : signed_bits(i->extended >> 12 & 4095, 12);
  } else {
    m->more = signed_bits((i->extra >> 19) << 4 | (i->extra >> 12 & 15), 17);
    m->in_a0 = i->extended_in_a0;
    m->a0 = i->extended_from;
    m->state = i->extended;
  }
  // (A buffer by addresses of 64 bits: nobody does that.)
  if (sfid == TO_UGM && address == 8 && how != FLAT && !m->stateless) return false;
  return true;
}
void eu_memory_ready(struct step *s, u32 grfs) {
  struct sending m;
  if (!eu_memory_of(&s->i, grfs, &m)) return;
  struct sending *const kept = eu_keep(sizeof *kept);
  *kept = m;
  s->sending = kept;
#ifdef __x86_64__
  static int newer = -1;
  if (newer < 0) newer = __builtin_cpu_supports("x86-64-v3") != 0;
  if (newer) {
    s->send = eu_memory_v3(kept);
    return;
  }
#endif
  s->send = eu_memory_any(kept);
}
