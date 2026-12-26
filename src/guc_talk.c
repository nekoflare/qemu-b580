// How GuC and the host talk (abi/guc_communication_mmio_abi.h,
// guc_communication_ctb_abi.h, guc_messages_abi.h): by registers, a request
// of up to 4 words in VF_SW_FLAG(0..3), whose answer overwrites the first;
// and by two rings in memory, one to GuC and one from it, each with its
// descriptor {head, tail, status}, once the host has told it where they are
// (SELF_CFG) and switched them on (CONTROL_CTB). The host rings the bell
// (GUC_HOST_INTERRUPT) for both; GuC raises GUC2HOST for what it writes.
//
// A real GuC 70.72.1 answered by registers in less than a ms, and on its ring
// in some µs (card-facts boots-2). A ring's descriptor that's wrong gets its
// status set, and GuC stops reading it: that's how the real one says it.
#include "host.h"
#include "guc.h"
#include <stdlib.h>
#include <string.h>

/** How long it takes to answer, at most how many messages it reads at a time, and the ring's status bits. */
enum { MMIO_TAKES = 20 * US, TAKES = 5 * US, AT_A_TIME = 32 };
enum { OVERFLOW = 1, UNDERFLOW = 2, MISMATCH = 4 };

void talk_reset(struct uc *u) {
  memset(u->config, 0, sizeof u->config);
  u->configured = 0;
  u->ct_on = u->ct_broken = false;
  u->outs = 0;
  u->opt_in = 0;
  u->yield_ms = u->yield_ratio = 0;
  u->activity_meta = u->activity_at = u->function_activity_at = u->function_activity_n = 0;
}

// --------------------------------------------------------------- registers

static void mmio_answered(struct uc *u, u32 answer) {
  if (u->c->o.guc_log) trace_message(u->c, uc_name(u), false, &answer, 1);
  poke(u->c, u->sw_flag, answer);
}
void talk_mmio_answer(struct uc *u, u32 type, u32 data0) {
  // Only the first word is GuC's: the others keep the request (card-facts results.md).
  uc_later(u, uc_scaled(u, MMIO_TAKES), mmio_answered, 1u << 31 | type << 28 | (data0 & 0x0fffffff));
}
static void mmio_request(struct uc *u, u32 unused) {
  u32 w[4];
  for (int i = 0; i < 4; i++) w[i] = peek(u->c, u->sw_flag + i * 4);
  if (w[0] >> 31 || w[0] == 0) return;
  if (u->c->o.guc_log) trace_message(u->c, uc_name(u), true, w, 4);
  const u32 type = FIELD(w[0], 30, 28);
  if (type != REQUEST) {
    say(u->c, WRONG, "%s is sent %08x by registers: of type %u, and by registers it takes requests (0) only "
        "(abi/guc_communication_mmio_abi.h). It's refused", uc_name(u), w[0], type);
    talk_mmio_answer(u, FAILURE, E_PROTOCOL);
    return;
  }
  ask_mmio(u, w, 4);
}

// ------------------------------------------------------------------ rings

static u32 desc_word(struct uc *u, u32 desc, int i) {
  u32 v = 0;
  ggtt_read(u->c, desc + i * 4, &v, 4, uc_name(u));
  return v;
}
static void desc_set(struct uc *u, u32 desc, int i, u32 v) { ggtt_write(u->c, desc + i * 4, &v, 4, uc_name(u)); }

/** A ring's descriptor is wrong: its status says how (and the other's, which the host may look at first), and GuC stops. */
static void ring_broken(struct uc *u, struct ring *r, u32 status, const char *why) {
  say(u->c, WRONG, "%s finds the ring %s wrong: %s. It sets the descriptor's status to %u and reads no more of it "
      "(xe_guc_ct.c: \"non-zero status\", CT_DEAD)", uc_name(u), r == &u->h2g ? "to it" : "from it", why, status);
  desc_set(u, r->desc, 2, desc_word(u, r->desc, 2) | status);
  u->ct_broken = true;
  irq_raise(u->c, u->source, BIT(15));
}

static void read_ring(struct uc *u, u32 unused);
static void flush(struct uc *u, u32 unused);

void talk_look(struct uc *u) {
  uc_later(u, uc_scaled(u, TAKES), mmio_request, 0);
  if (u->ct_on && !u->ct_broken) uc_later(u, uc_scaled(u, 2 * TAKES), read_ring, 0);
}

static void read_ring(struct uc *u, u32 unused) {
  struct ring *r = &u->h2g;
  if (!u->ct_on || u->ct_broken || !u->running) return;
  // (What it has to say first: a GuC whose answers aren't taken doesn't take more.)
  if (u->outs > OUTS - 64) {
    uc_later(u, 100 * US, read_ring, 0);
    return;
  }
  const u32 head = desc_word(u, r->desc, 0), tail = desc_word(u, r->desc, 1), status = desc_word(u, r->desc, 2);
  if (status != 0) return;
  if (head != r->head) return ring_broken(u, r, MISMATCH, "its head was changed by the host, which only GuC moves");
  if (tail >= r->words) return ring_broken(u, r, OVERFLOW, "its tail is past its end");
  u32 *ring = malloc(r->words * 4);
  if (!ggtt_read(u->c, r->at, ring, r->words * 4, uc_name(u))) {
    free(ring);
    return ring_broken(u, r, OVERFLOW, "it isn't all in the GGTT");
  }
  int taken = 0;
  while (r->head != tail && taken < AT_A_TIME && u->running && !u->ct_broken) {
    const u32 first = ring[r->head];
    // A word of 0 is nothing: what's left before the ring's end when a message doesn't fit (xe_guc_ct.c h2g_write).
    if (first == 0) {
      r->head = (r->head + 1) % r->words;
      continue;
    }
    const u32 n = first & 0xff, have = (tail - r->head + r->words) % r->words;
    if (FIELD(first, 15, 12) != 0 || FIELD(first, 11, 8) != 0 || n == 0) {
      free(ring);
      return ring_broken(u, r, UNDERFLOW, "a message's header has a format other than HXG (15:12), bits 11:8 set, or no words");
    }
    if (n + 1 > have) {
      free(ring);
      return ring_broken(u, r, UNDERFLOW, "a message is longer than what's between head and tail");
    }
    u32 w[256];
    for (u32 i = 0; i < n; i++) w[i] = ring[(r->head + 1 + i) % r->words];
    r->head = (r->head + n + 1) % r->words;
    taken++;
    if (u->c->o.guc_log) trace_message(u->c, uc_name(u), true, w, n);
    ask(u, (u16)(first >> 16), w, n);
  }
  free(ring);
  desc_set(u, r->desc, 0, r->head);
  if (r->head != tail && u->running) uc_later(u, uc_scaled(u, TAKES), read_ring, 0);
}

/** All of n bytes from at are in the GGTT. */
static bool mapped(struct card *c, u32 at, u32 n) {
  for (u32 p = at / PAGE; p <= (at + n - 1) / PAGE; p++)
    if (!(ggtt_entry_read(c, p) & 1)) return false;
  return true;
}

u32 talk_enable(struct uc *u, bool on) {
  struct card *c = u->c;
  if (!on) {
    u->ct_on = false;
    return 0;
  }
  // The rings' places (abi/guc_klvs_abi.h 0x902 to 0x907): GGTT addresses, and sizes in bytes.
  const u32 need = 0xfc;
  if ((u->configured & need) != need) {
    say(c, WRONG, "%s is told to switch its rings on (4509), and it wasn't told all of where they are: SELF_CFG's keys "
        "902 to 907 (xe_guc_ct.c guc_ct_ctb_h2g_register). It's refused", uc_name(u));
    return E_PARAMETER;
  }
  struct ring *rings[2] = {&u->h2g, &u->g2h};
  for (int i = 0; i < 2; i++) {
    struct ring *r = rings[i];
    const u64 at = u->config[2 + i * 3], desc = u->config[3 + i * 3], bytes = u->config[4 + i * 3];
    if (at >> 32 || desc >> 32 || at % 4 != 0 || desc % 4 != 0 || bytes % 4 != 0 || bytes == 0 || bytes > 4 * MIB) {
      say(c, WRONG, "%s's ring %s is %llx bytes at %llx, its descriptor at %llx: they're in the GGTT, whole words. It's "
          "refused", uc_name(u), i == 0 ? "to it" : "from it", (unsigned long long)bytes, (unsigned long long)at,
          (unsigned long long)desc);
      return E_PARAMETER;
    }
    u32 d[3];
    if (!mapped(c, (u32)at, (u32)bytes) || !mapped(c, (u32)desc, 64) || !ggtt_read(c, (u32)desc, d, sizeof d, uc_name(u))) {
      say(c, WRONG, "%s's ring %s (%llx bytes at %llx, its descriptor at %llx) isn't all in the GGTT: it's refused (0x80)",
          uc_name(u), i == 0 ? "to it" : "from it", (unsigned long long)bytes, (unsigned long long)at,
          (unsigned long long)desc);
      return E_GGTT;
    }
    if (d[0] != 0 || d[1] != 0 || d[2] != 0)
      say(c, NOTE, "%s's ring %s has its descriptor at %u, %u, %u as it's switched on: Linux zeroes it (xe_guc_ct.c "
          "guc_ct_ctb_h2g_init); GuC begins where it says", uc_name(u), i == 0 ? "to it" : "from it", d[0], d[1], d[2]);
    *r = (struct ring){(u32)at, (u32)desc, (u32)(bytes / 4), d[0] % (u32)(bytes / 4), d[1] % (u32)(bytes / 4)};
  }
  if (u->h2g.words < 64 || u->g2h.words < 64)
    say(c, UNKNOWN, "%s's rings are %u and %u words: Linux has 1024 and 32768 (xe_guc_ct.c CTB_H2G_BUFFER_SIZE)",
        uc_name(u), u->h2g.words, u->g2h.words);
  u->ct_on = true;
  u->ct_broken = false;
  // (Once its rings are on, its status as a real one's under Linux: 8003f0ec.)
  uc_status(u, ROM_JUMP_PASSED, KERNEL_READY, 1u << 31 | 3u << 16);
  return 0;
}

// --------------------------------------------------------- into the ring

void talk_send(struct uc *u, u64 ns, u16 fence, const u32 *w, u32 n) {
  if (n > 16) bug("an answer of %u words", n);
  if (!u->running) return;
  if (u->outs == OUTS) {
    uc_dies(u, "what it has to say isn't taken from its ring, and it has no more room");
    return;
  }
  const u64 now = now_ns(u->c);
  u64 due = now + ns;
  // In the order they were made: GuC is one thread.
  if (u->outs > 0 && u->out[u->outs - 1].due > due) due = u->out[u->outs - 1].due;
  struct out *o = &u->out[u->outs++];
  *o = (struct out){due, fence, (u8)n, {0}};
  memcpy(o->w, w, n * 4);
  if (u->outs == 1) uc_later(u, due - now, flush, 0);
}
void talk_event(struct uc *u, u64 ns, u32 action, const u32 *data, u32 n) {
  u32 w[16] = {1u << 31 | EVENT << 28 | (action & 0xffff)};
  memcpy(w + 1, data, n * 4);
  talk_send(u, ns, 0, w, n + 1);
}

static void flush(struct uc *u, u32 unused) {
  struct ring *r = &u->g2h;
  const u64 now = now_ns(u->c);
  u32 sent = 0, done = 0;
  bool room = true;
  // (Nobody hears of a reset before it's done.)
  if (u->outs > 0 && !host_ended(u->c)) return uc_later(u, 100 * US, flush, 0);
  while (done < u->outs && u->out[done].due <= now && u->ct_on && !u->ct_broken) {
    const struct out *o = &u->out[done];
    const u32 head = desc_word(u, r->desc, 0);
    if (desc_word(u, r->desc, 2) != 0) break;
    if (head >= r->words) {
      ring_broken(u, r, OVERFLOW, "its head is past its end");
      break;
    }
    const u32 free_ = (head - r->tail - 1 + r->words) % r->words;
    if (o->n + 1u > free_) {
      room = false;
      break;
    }
    // (It may go round the end: the host reads it so, xe_guc_ct.c g2h_read.)
    const u32 header = (u32)o->fence << 16 | o->n;
    ggtt_write(u->c, r->at + r->tail * 4, &header, 4, uc_name(u));
    r->tail = (r->tail + 1) % r->words;
    for (u32 i = 0; i < o->n; i++) {
      ggtt_write(u->c, r->at + r->tail * 4, &o->w[i], 4, uc_name(u));
      r->tail = (r->tail + 1) % r->words;
    }
    if (u->c->o.guc_log) trace_message(u->c, uc_name(u), false, o->w, o->n);
    sent++;
    done++;
  }
  if (!u->ct_on || u->ct_broken) done = u->outs;
  if (sent > 0) {
    desc_set(u, r->desc, 1, r->tail);
    irq_raise(u->c, u->source, BIT(15));
  }
  memmove(u->out, u->out + done, (u->outs - done) * sizeof *u->out);
  u->outs -= done;
  if (u->outs > 0) {
    const u64 next = u->out[0].due > now ? u->out[0].due - now : 0;
    uc_later(u, room ? next : 50 * US, flush, 0);
    if (!room) say(u->c, NOTE, "%s has more to say, and its ring to the host is full: it waits until the host reads it",
                   uc_name(u));
  }
}
