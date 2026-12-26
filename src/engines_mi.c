// The MI commands, which every engine has, and what a PIPE_CONTROL writes.
// Their fields are from Mesa's genxml for Xe2 (gen125.xml, xe2.xml), their
// use from Linux's xe_ring_ops.c, xe_lrc.c, xe_gt.c, and Mesa's mi_builder.h.
#include "engines.h"
#include "host.h"
#include <string.h>

/** Interrupts' reasons, xe_irq_regs.h. */
enum { USER_INTERRUPT = BIT(0), FLUSHED = BIT(4), WAITS_FOR_SEMAPHORE = BIT(11) };
/** Offsets of an engine's registers. */
enum {
  NOPID = 0x94,
  HWS_PGA = 0x80,
  MI_MODE = 0x9c,
  START_ADDR = 0x150,
  START_ADDR_UDW = 0x170,
  RESULT_2 = 0x3bc,
  SRC0 = 0x400,
  SRC1 = 0x408,
  DATA = 0x410,
  RESULT = 0x418,
  GPR = 0x600
};

/** An address of a command's: 48 bits of the context's space, 32 of the GGTT. */
static struct place place(u32 low, u32 high, bool ggtt) {
  const u64 at = ((u64)high << 32 | low) & ~3ull;
  return (struct place){ggtt ? at & ONES : at & 0xffffffffffffull, ggtt};
}
/** false: it's a program's batch, which reaches the GGTT by nothing; the command is passed over then. */
static bool lets(struct card *c, struct engine_state *e, bool ggtt) {
  if (!ggtt || privileged(e)) return true;
  engine_say(c, e, WRONG, "is by the GGTT, which a program's batch may not reach: nothing happens");
  return false;
}
/** Of a register some engines don't have. */
static u32 own_or(struct card *c, const struct engine_state *e, u32 off, u32 otherwise) {
  const struct reg *r = reg_find(c, e->info->base + off);
  return r != NULL ? r->value : otherwise;
}

// -------------------------------------------------------------------- MATH

static u64 general(struct card *c, const struct engine_state *e, u32 n) {
  return own(c, e, GPR + n * 8) | (u64)own(c, e, GPR + 4 + n * 8) << 32;
}
static void general_set(struct card *c, const struct engine_state *e, u32 n, u64 v) {
  own_set(c, e, GPR + n * 8, (u32)v);
  own_set(c, e, GPR + 4 + n * 8, (u32)(v >> 32));
}
/** xe_alu_commands.h: two sources, an accumulator and its flags, 16 registers of 64 bits. */
static enum result math(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  enum { SRCA = 0x20, SRCB = 0x21, ACCU = 0x31, ZF = 0x32, CF = 0x33 };
  u64 a = 0, b = 0, accumulator = 0;
  bool carry = false;
  for (u32 i = 0; i < n; i++) {
    const u32 op = FIELD(w[i], 31, 20), one = FIELD(w[i], 19, 10), two = FIELD(w[i], 9, 0);
    switch (op) {
    case 0x000: // NOOP
    case 0x001: // FENCE_RD
    case 0x002: // FENCE_WR
      continue;
    case 0x080: // LOAD, LOADINV, LOAD0, LOAD1
    case 0x480:
    case 0x081:
    case 0x481: {
      const bool plain = op & 1;
      if (one != SRCA && one != SRCB)
        return engine_bad(c, e, "loads into operand %x, and that's no source (%08x)", one, w[i]);
      if (!plain && two > 15) return engine_bad(c, e, "loads operand %x, and there are 16 registers (%08x)", two, w[i]);
      u64 v = plain ? 0 : general(c, e, two);
      if (op & 0x400) v = ~v;
      *(one == SRCA ? &a : &b) = v;
      continue;
    }
    case 0x100: accumulator = a + b, carry = accumulator < a; continue;
    case 0x101: accumulator = a - b, carry = a < b; continue;
    case 0x102: accumulator = a & b, carry = false; continue;
    case 0x103: accumulator = a | b, carry = false; continue;
    case 0x104: accumulator = a ^ b, carry = false; continue;
    case 0x105:
    case 0x106:
    case 0x107:
      // (Mesa's mi_ishl(): only by a power of two, at most 32.)
      if (b > 32 || (b & (b - 1)) != 0)
        engine_say(c, e, WRONG, "shifts by %llu: it only shifts by 0, 1, 2, 4, 8, 16 or 32", (unsigned long long)b);
      accumulator = op == 0x105 ? a << (b & 63) : op == 0x106 ? a >> (b & 63) : (u64)((i64)a >> (b & 63));
      carry = false;
      continue;
    case 0x180: // STORE, STOREINV
    case 0x580: {
      if (one > 15 || two < ACCU || two > CF) return engine_bad(c, e, "stores operand %x in %x (%08x)", two, one, w[i]);
      const u64 v = two == ACCU ? accumulator : (two == ZF ? accumulator == 0 : carry) ? ~0ull : 0;
      general_set(c, e, one, op == 0x580 ? ~v : v);
      continue;
    }
    case 0x082:   // LOADIND
    case 0x181: { // STOREIND
      const u32 which = op == 0x082 ? one : two;
      if (which > 15 || (op == 0x082 ? two : one) != ACCU)
        return engine_bad(c, e, "has %08x, whose operands make no sense", w[i]);
      const struct place at = place((u32)accumulator, (u32)(accumulator >> 32), !e->has_space);
      u64 v = general(c, e, which);
      if (op == 0x181 ? !engine_write(c, e, at, &v, 8, "STOREIND") : !engine_read(c, e, at, &v, 8, "LOADIND"))
        return FAULTED;
      if (op == 0x082) general_set(c, e, which, v);
      continue;
    }
    default: return engine_bad(c, e, "has %08x, which is no instruction of it", w[i]);
    }
  }
  return DONE;
}

// ------------------------------------------------------------------ ATOMIC

/** Mesa's Atomic_OPCODE: bits 4:0 are the operation, 5 has it on 64 bits, 6 on 128. */
static enum result atomic(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  const u32 op = FIELD(w[0], 15, 8), what = op & 0x1f, size = op & 0x40 ? 16 : op & 0x20 ? 8 : 4;
  const bool ggtt = w[0] & BIT(22), within = w[0] & BIT(18);
  static const char *const names[] = {NULL,  "AND",  "OR",   "XOR",  "MOVE", "INC",  "DEC",    "ADD",
                                      "SUB", "RSUB", "IMAX", "IMIN", "UMAX", "UMIN", "CMP_WR", "PREDEC"};
  if (what == 0 || what >= COUNT(names) || (size == 16 && what != 0xe))
    return engine_bad(c, e, "has %02x for its operation", op);
  if (n != (within ? 11u : 3u) && !(within && n >= (size == 16 ? 11u : size == 8 ? 7u : 5u)))
    return engine_bad(c, e, "has %u words: with its operands in it it's 11, without them 3", n);
  if (!lets(c, e, ggtt)) return DONE;
  // Words 3, 5, 7, 9 are the first operand's, 4, 6, 8, 10 the second's; or they're in R0 and R1, R2 and R3.
  u64 one[2] = {0, 0}, two[2] = {0, 0}, old[2] = {0, 0};
  if (within)
    for (u32 i = 0; i < 4 && 4 + 2 * i < n; i++) {
      one[i / 2] |= (u64)w[3 + 2 * i] << (32 * (i % 2));
      two[i / 2] |= (u64)w[4 + 2 * i] << (32 * (i % 2));
    }
  else
    for (u32 i = 0; i < 2; i++) one[i] = general(c, e, i), two[i] = general(c, e, 2 + i);
  const struct place at = place(w[1], w[2] & 0xffff, ggtt);
  if (at.at % size != 0)
    engine_say(c, e, WRONG, "is on %u bytes at %llx, which it isn't aligned to", size, (unsigned long long)at.at);
  if (!engine_read(c, e, at, old, size, names[what])) return FAULTED;
  const u32 bits = size == 4 ? 32 : 64;
  const u64 mask = bits == 32 ? ONES : ~0ull, x = old[0], y = one[0] & mask;
  const i64 sx = (i64)(x << (64 - bits)), sy = (i64)(y << (64 - bits));
  u64 now[2] = {x, old[1]};
  switch (what) {
  case 0x1: now[0] = x & y; break;
  case 0x2: now[0] = x | y; break;
  case 0x3: now[0] = x ^ y; break;
  case 0x4: now[0] = y; break;
  case 0x5: now[0] = x + 1; break;
  case 0x6:
  case 0xf: now[0] = x - 1; break;
  case 0x7: now[0] = x + y; break;
  case 0x8: now[0] = x - y; break;
  case 0x9: now[0] = y - x; break;
  case 0xa: now[0] = sx > sy ? x : y; break;
  case 0xb: now[0] = sx < sy ? x : y; break;
  case 0xc: now[0] = x > y ? x : y; break;
  case 0xd: now[0] = x < y ? x : y; break;
  case 0xe:
    if (x == y && old[1] == (size == 16 ? one[1] : 0)) now[0] = two[0], now[1] = two[1];
    break;
  }
  if (!engine_write(c, e, at, now, size, names[what])) return FAULTED;
  // What was there goes to R4 and R5 (PREDEC gives what is).
  if (w[0] & BIT(16)) {
    general_set(c, e, 4, (what == 0xf ? now[0] : old[0]) & mask);
    if (size == 16) general_set(c, e, 5, old[1]);
  }
  return DONE;
}

// ----------------------------------------------------------------- flushes

/** Where a flush writes: an index is of the context's status page. */
static struct place written_to(const struct engine_state *e, u32 low, u32 high, bool ggtt, bool index) {
  if (index) return (struct place){e->lrca + (low & 0xff8), true};
  return place(low & ~7u, high & 0xffff, ggtt);
}
/** What a post-sync operation puts there: 1 the command's data, 3 the time. */
static bool post_sync(struct card *c, struct engine_state *e, u32 what, struct place to, const u32 *data, u32 n) {
  u64 v = n > 1 ? data[0] | (u64)data[1] << 32 : data[0];
  u32 bytes = n > 1 ? 8 : 4;
  if (what == 3) v = gt_ticks(c), bytes = 8;
  if (what == 2) v = own_or(c, e, 0x350, 0) | (u64)own_or(c, e, 0x354, 0) << 32, bytes = 8;
  return engine_write(c, e, to, &v, bytes, "its post-sync write");
}

static enum result flush_dw(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (is_render(e)) return engine_bad(c, e, "is no command of the render engine's: PIPE_CONTROL is");
  if (n < 4 || n > 5) return engine_bad(c, e, "has %u words: it's 4 or 5", n);
  const u32 what = FIELD(w[0], 15, 14);
  const bool index = w[0] & BIT(21), ggtt = w[1] & BIT(2);
  if (what == 2) return engine_bad(c, e, "has a post-sync operation of 2, and there's none");
  if (w[0] & BIT(18)) {
    if (what == 0)
      engine_say(c, e, WRONG,
                 "empties the TLBs without a post-sync write: bit 18 only counts with one (bits 15:14 are 1 or 3)");
    else if (e->has_space) {
      tlb_forget(c, e->space.asid, 0, ~0ull);
      engine_forget_views(e);
    }
  }
  if (what != 0 && lets(c, e, ggtt || index)) {
    const struct place to = written_to(e, w[1], w[2], ggtt, index);
    if (!post_sync(c, e, what, to, w + 3, n - 3)) return FAULTED;
  }
  if (w[0] & BIT(8)) irq_raise(c, (enum source)e->id, FLUSHED);
  return DONE;
}

enum result pipe_control(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  /** PIPE_CONTROL_3D_ENGINE_FLAGS, xe_ring_ops.c. */
  const u32 only_3d = BIT(12) | BIT(0) | BIT(28) | BIT(13) | BIT(1) | BIT(17) | BIT(25) | BIT(4) | BIT(19);
  if (is_copy(e) || is_media(e))
    return engine_bad(c, e, "is a command of render and compute engines: this one has MI_FLUSH_DW");
  if (n != 6) return engine_bad(c, e, "has %u words: it's 6", n);
  const u32 flags = w[1], what = FIELD(flags, 15, 14);
  const bool index = flags & BIT(21), ggtt = flags & BIT(24);
  // (The render target's and the depth cache's flush Mesa's iris sends on compute engines, too, before it changes
  // STATE_BASE_ADDRESS, and B580s run with it.)
  const u32 harmless = BIT(12) | BIT(0);
  if (is_compute(e) && (flags & only_3d) != 0 && (flags & only_3d & ~harmless) == 0)
    engine_say(c, e, NOTE,
               "flushes caches of the 3D pipeline (%08x of %08x), and a compute engine has none: nothing comes of it",
               flags & only_3d, flags);
  else if (is_compute(e) && (flags & only_3d) != 0)
    engine_say(c, e, WRONG,
               "has flags (%08x of %08x) that need a 3D pipeline, and a compute engine has none: it may hang by them",
               flags & only_3d, flags);
  if (flags & BIT(18)) {
    if (!(flags & BIT(20)))
      engine_say(c, e, WRONG,
                 "empties the TLBs (bit 18) without a stall of the command streamer (bit 20), which that needs");
    if (e->has_space) {
      tlb_forget(c, e->space.asid, 0, ~0ull);
      engine_forget_views(e);
    }
  }
  // (It doesn't write the L2 to memory: on this card only XE2_GLOBAL_INVAL does, Wa_16023588340. So l2_flushed() isn't
  // called.)
  const struct job j = {e->id, e->info->name, e->space, privileged(e)};
  render_flush(c, &j, w[0], flags);
  if (flags & BIT(23)) {
    engine_set(c, e, w[2] & 0x7ffffc, w[4]);
  } else if (what != 0 && lets(c, e, ggtt || index)) {
    if (!index && w[2] % 8 != 0) engine_say(c, e, WRONG, "writes to %08x: its lower 3 bits are lost", w[2]);
    if (!post_sync(c, e, what, written_to(e, w[2], w[3], ggtt, index), w + 4, 2)) return FAULTED;
  }
  if (flags & BIT(8)) irq_raise(c, (enum source)e->id, FLUSHED);
  return DONE;
}

// -------------------------------------------------------- jumps and waits

/** How a word of memory's compares to one of the command's (MAD or SAD, IDD or SDD). */
static bool compares(u32 how, u32 memory, u32 word) {
  switch (how) {
  case 0: return memory > word;
  case 1: return memory >= word;
  case 2: return memory < word;
  case 3: return memory <= word;
  case 4: return memory == word;
  default: return memory != word;
  }
}

static enum result batch_start(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 3) return engine_bad(c, e, "has %u words: it's 3", n);
  const bool ggtt = !(w[0] & BIT(8)), nested = w[0] & BIT(22);
  // Bit 15: MI_SET_PREDICATE's result has it passed over. (Without it it's carried out in any case.)
  if (e->passes && w[0] & BIT(15)) return DONE;
  if (ggtt && !privileged(e))
    return engine_bad(c, e, "goes to a batch by the GGTT (bit 8 is off), which a program's may not");
  if (!ggtt && !e->has_space)
    return engine_bad(
        c, e,
        "goes to a batch in the context's own space (bit 8 is on), and it has none: its descriptor's bit 8 is off");
  const u32 upper = w[2] >> 16, sign = w[2] & BIT(15) ? 0xffff : 0;
  if (!ggtt && upper != sign && upper != 0)
    engine_say(c, e, WRONG, "goes to %08x%08x: addresses have 48 bits, and bit 47 in all above it", w[2], w[1]);
  const struct place to = place(w[1], w[2], ggtt);
  if (e->depth == 0 && !ggtt && host_takes(c, e, to.at)) return host_batch(c, e, to.at);
  const u64 from = e->command_at;
  const bool again = e->depth > 0 && to.at <= from && from - to.at < 256 && e->batch[e->depth - 1].ggtt == ggtt;
  if (e->depth == 0) {
    e->depth = 1;
  } else if (own(c, e, MI_MODE) & BIT(12)) {
    // Bit 22: this one goes on after it; else it takes its place.
    if (nested && e->depth == NESTED)
      return engine_bad(c, e, "starts a batch within %d others: that's one more than there's room for", NESTED);
    if (nested) e->depth++;
  } else {
    // Without RING_MI_MODE's bit 12 there are two levels, and bit 22 says which it is.
    e->depth = nested ? 2 : 1;
  }
  e->batch[e->depth - 1] = to;
  e->reads_batch.good = false;
  e->stale_from = e->stale_to = 0;
  own_set(c, e, START_ADDR, (u32)to.at);
  own_set(c, e, START_ADDR_UDW, (u32)(to.at >> 32));
  // A loop of a few words that waits for somebody, or for ever: a drivers' hang looks like this. It needn't take all of
  // a computer's CPU.
  if (again && e->idle_commands > 4096) e->pause = TURNS_ROUND;
  return DONE;
}
static enum result batch_end(struct card *c, struct engine_state *e, bool all) {
  if (e->depth == 0) return engine_bad(c, e, "ends a batch, and is in the ring");
  // xe_bb.c: an engine reads on past the end, 1 KiB on render and compute engines, 512 bytes on others.
  const struct place at = e->batch[e->depth - 1];
  const u64 on = at.at + (is_render(e) || is_compute(e) ? 1024 : 512) - 4;
  u64 left;
  if (on / PAGE != (at.at - 4) / PAGE &&
      (at.ggtt ? !(ggtt_peek(c, (u32)(on / PAGE)) & 1)
               : space_at(c, &e->space, on, &left, NULL, false, e->info->name) == NULL))
    engine_say(c, e, WRONG,
               "ends a batch, and the memory after it isn't mapped as far as the engine reads on (%llx): it may fault "
               "there. Leave %u bytes",
               (unsigned long long)on, is_render(e) || is_compute(e) ? 1024 : 512);
  e->depth = all ? 0 : e->depth - 1;
  e->reads_batch.good = false;
  e->stale_from = e->stale_to = 0;
  return DONE;
}

static enum result semaphore(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 5 && n != 4) return engine_bad(c, e, "has %u words: it's 5", n);
  const u32 how = FIELD(w[0], 14, 12);
  if (how > 5) return engine_bad(c, e, "compares by %u, and there are 0 to 5", how);
  if (w[0] & BIT(17)) engine_say(c, e, UNKNOWN, "has its data elsewhere (bit 17): it's taken as it is");
  const bool ggtt = w[0] & BIT(22), of_register = w[0] & BIT(16);
  u32 is;
  if (of_register) {
    is = engine_get(c, e, w[2] & 0x7ffffc);
  } else {
    if (!lets(c, e, ggtt)) return DONE;
    if (!engine_read(c, e, place(w[2], w[3], ggtt), &is, 4, "the semaphore")) return FAULTED;
  }
  if (compares(how, is, w[1])) {
    gpu_look(c);
    return DONE;
  }
  if (!(w[0] & BIT(15)))
    engine_say(c, e, NOTE,
               "waits for a signal (bit 15 is off): the card only looks again once MI_SEMAPHORE_SIGNAL or GuC tells "
               "it; here it polls");
  e->wait_at = place(w[2], w[3], ggtt).at;
  e->wait_is = is;
  e->wait_for = w[1];
  e->point = true;
  // At its first look only. (GT_WAIT_SEMAPHORE_INTERRUPT. GuC's own code has another context run then, if the driver opted in: KLV 4003.)
  if (e->pause_ns == 0) irq_raise(c, (enum source)e->id, WAITS_FOR_SEMAPHORE);
  return engine_wait(c, e);
}

/** MI_PREDICATE: compares SRC0 and SRC1, and combines that with the result there is. */
static enum result predicate(struct card *c, struct engine_state *e, u32 w) {
  if (reg_find(c, e->info->base + SRC0) == NULL) return engine_bad(c, e, "is a command of render and compute engines");
  const u64 a = own(c, e, SRC0) | (u64)own(c, e, SRC0 + 4) << 32, b = own(c, e, SRC1) | (u64)own(c, e, SRC1 + 4) << 32;
  const u64 d = own(c, e, DATA) | (u64)own(c, e, DATA + 4) << 32;
  const u32 load = FIELD(w, 7, 6), how = FIELD(w, 1, 0);
  const bool is = own(c, e, RESULT) & 1;
  bool now = how == 0 || (how == 2 && a == b) || (how == 3 && a - b == d);
  if (load == 0) now = is;
  if (load == 3) now = !now;
  switch (FIELD(w, 4, 3)) {
  case 1: now = now && is; break;
  case 2: now = now || is; break;
  case 3: now = now != is; break;
  }
  own_set(c, e, RESULT, now);
  return DONE;
}

// -------------------------------------------------------------- all of them

/** Words of those whose number is one of two; 0: checked elsewhere, or any. */
static const u8 LENGTHS[64][2] = {
    [0x1b] = {2, 2}, [0x1d] = {2, 2}, [0x21] = {3, 4}, [0x24] = {4, 4}, [0x28] = {4, 4},
    [0x29] = {4, 4}, [0x2a] = {3, 3}, [0x2e] = {5, 5}, [0x36] = {4, 4},
};

enum result mi_command(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  const u32 op = FIELD(w[0], 28, 23);
  const bool of_engine = w[0] & BIT(19), ggtt = w[0] & BIT(22);
  if (LENGTHS[op][0] != 0 && (n < LENGTHS[op][0] || n > LENGTHS[op][1]))
    return engine_bad(c, e, "has %u words: it's %u", n, LENGTHS[op][0]);
  switch (op) {
  case 0x00:
    if (w[0] & BIT(22)) own_set(c, e, NOPID, FIELD(w[0], 21, 0));
    return DONE;
  case 0x01: {
    const u32 how = FIELD(w[0], 3, 0);
    const bool two = own_or(c, e, RESULT_2, 0) & 1, one = own_or(c, e, RESULT, 0) & 1;
    if (how > 4 && how != 15) return engine_bad(c, e, "has %u for its condition, and there are 0 to 4 and 15", how);
    e->passes = how == 15 || (how == 1 && !two) || (how == 2 && two) || (how == 3 && !one) || (how == 4 && one);
    return DONE;
  }
  case 0x02: irq_raise(c, (enum source)e->id, USER_INTERRUPT); return DONE;
  case 0x05:
    // Bit 8 has bit 0 count: on, nothing's read ahead of what's carried out.
    if (w[0] & BIT(8)) {
      e->reads_ahead = !(w[0] & 1);
      e->stale_from = e->stale_to = 0;
    }
    e->point = true;
    return DONE;
  case 0x08:
    if (!privileged(e)) engine_say(c, e, WRONG, "is the kernel's: in a program's batch nothing happens");
    else e->arbitrates = w[0] & 1;
    return DONE;
  case 0x09: return DONE;
  case 0x0a: return batch_end(c, e, false);
  case 0x0c: return predicate(c, e, w[0]);
  case 0x1a: return math(c, e, w + 1, n - 1);
  case 0x1c: return semaphore(c, e, w, n);
  case 0x20: {
    const bool two = w[0] & BIT(21);
    if (n < 4 || (two && n % 2 == 0))
      return engine_bad(c, e, "has %u words, for %s", n, two ? "pairs of them" : "words");
    // xe_migrate.c, MAX_PTE_PER_SDI: 3fe is the most the length may be.
    if (n > 0x400) return engine_bad(c, e, "has %u words: 1024 is the most", n);
    if (!lets(c, e, ggtt)) return DONE;
    if (two && w[1] % 8 != 0)
      engine_say(c, e, WRONG, "stores 64 bits at a time at %08x, which it isn't aligned to", w[1]);
    return engine_write(c, e, place(w[1], w[2] & 0xffff, ggtt), w + 3, (n - 3) * 4, "its data") ? DONE : FAULTED;
  }
  case 0x21: {
    if (!(w[0] & BIT(21)) && !lets(c, e, true)) return DONE;
    const u32 page = w[0] & BIT(21) ? e->lrca : own(c, e, HWS_PGA);
    return engine_write(c, e, (struct place){page + (w[1] & 0xffc), true}, w + 2, (n - 2) * 4, "its data") ? DONE
                                                                                                           : FAULTED;
  }
  case 0x22: {
    if (n % 2 == 0) return engine_bad(c, e, "has %u words: registers and values come in pairs after the first", n);
    for (u32 i = 1; i < n; i += 2) {
      u32 at = engine_offset(e, w[i], of_engine);
      // Bit 17: the render engine's own registers are this one's.
      if (w[0] & BIT(17) && at >= 0x2000 && at < 0x3000) at = engine_offset(e, at, true);
      engine_set(c, e, at, w[i + 1]);
      if (engine_programs(c, e, at)) host_heard(c, e, (const u32[]){0x11000001, at, w[i + 1]}, 3);
    }
    return DONE;
  }
  case 0x24: {
    if (w[0] & BIT(21) && !(own_or(c, e, RESULT, 0) & 1)) return DONE;
    if (!lets(c, e, ggtt)) return DONE;
    const u32 v = engine_get(c, e, engine_offset(e, w[1], of_engine));
    return engine_write(c, e, place(w[2], w[3], ggtt), &v, 4, "its data") ? DONE : FAULTED;
  }
  case 0x26: return flush_dw(c, e, w, n);
  case 0x28: {
    // A report of the performance counters': its number, the time, whose it is, the context's clock. Nothing is
    // counted.
    if (is_copy(e) || is_media(e)) return engine_bad(c, e, "is a command of render and compute engines");
    if (!lets(c, e, w[1] & 1)) return DONE;
    const u64 report[32] = {w[3], gt_ticks(c), e->lrca, engine_clock(c, e)};
    return engine_write(c, e, place(w[1] & ~63u, w[2], w[1] & 1), report, sizeof report, "its report") ? DONE : FAULTED;
  }
  case 0x29: {
    if (!lets(c, e, ggtt)) return DONE;
    u32 v;
    if (!engine_read(c, e, place(w[2], w[3], ggtt), &v, 4, "its data")) return FAULTED;
    engine_set(c, e, engine_offset(e, w[1], of_engine), v);
    return DONE;
  }
  case 0x2a:
    engine_set(c, e, engine_offset(e, w[2], of_engine), engine_get(c, e, engine_offset(e, w[1], w[0] & BIT(18))));
    return DONE;
  case 0x2e: {
    const bool to = w[0] & BIT(21), from = w[0] & BIT(22);
    if (!lets(c, e, to || from)) return DONE;
    u32 v;
    return engine_read(c, e, place(w[3], w[4], from), &v, 4, "its source") &&
                   engine_write(c, e, place(w[1], w[2], to), &v, 4, "its data")
               ? DONE
               : FAULTED;
  }
  case 0x2f: return atomic(c, e, w, n);
  case 0x31: return batch_start(c, e, w, n);
  case 0x36: {
    if (FIELD(w[0], 14, 12) > 5) return engine_bad(c, e, "compares by %u, and there are 0 to 5", FIELD(w[0], 14, 12));
    if (!(w[0] & BIT(21))) {
      engine_say(c, e, UNKNOWN,
                 "has bit 21 (Compare Semaphore) off: what it does then isn't known here, and the batch goes on");
      return DONE;
    }
    if (!lets(c, e, ggtt)) return DONE;
    // With bit 19 the word after it says which bits of it count. It goes on if the comparison holds.
    u32 is[2] = {0, ONES};
    if (!engine_read(c, e, place(w[2] & ~7u, w[3], ggtt), is, w[0] & BIT(19) ? 8 : 4, "what it compares"))
      return FAULTED;
    return compares(FIELD(w[0], 14, 12), is[0] & is[1], w[1]) ? DONE : batch_end(c, e, !(w[0] & BIT(18)));
  }
  case 0x0b: // MI_SUSPEND_FLUSH
  case 0x0d: // MI_TOPOLOGY_FILTER
  case 0x0e: // MI_SET_APPID
  case 0x1b: // MI_SEMAPHORE_SIGNAL: who waits polls
  case 0x1d: // MI_FORCE_WAKEUP: what an engine needs is awake
    return DONE;
  case 0x03:
  case 0x04:
  case 0x06:
  case 0x07:
  case 0x0f:
  case 0x12:
  case 0x13:
  case 0x14:
  case 0x18:
  case 0x27:
  case 0x2b: engine_say(c, e, UNKNOWN, "isn't carried out here: it's passed over"); return DONE;
  default: return engine_bad(c, e, "isn't one the card has");
  }
}
