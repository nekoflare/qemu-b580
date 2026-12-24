// A program's machine code, as the GPU's translator is given it: how long it is
// (nothing says that: it's to be read), and whether it's still what it was.
#include "eu.h"
#include "gpu_text.h"
#include <stdlib.h>
#include <string.h>

enum {
  /** A program's length at most, in bytes. */
  CODE_MOST = 256 * 1024,
  TEXTS = 1024,
};
struct gpu_texts {
  struct gpu_text texts[TEXTS];
};
struct gpu_texts *gpu_texts_new(void) { return calloc(1, sizeof(struct gpu_texts)); }
void gpu_texts_free(struct gpu_texts *all) {
  for (u32 i = 0; all != NULL && i < TEXTS; i++) free(all->texts[i].bytes);
  free(all);
}

/** Reads whole pages of code, from `at` on: false if they're not there. Nothing's said of that: whoever runs it will. */
static bool more_code(struct card *c, const struct space *s, u64 at, u8 **bytes, u32 *n) {
  struct region_look l;
  bool writable, plain;
  space_look(c, s, at + *n, &l);
  const u64 va = at + *n, e = l.pages != NULL ? l.pages[va / PAGE % 512] : l.large;
  const u8 *const from = entry_look(c, e, va, l.pages == NULL, &writable, &plain);
  const u32 part = PAGE - (u32)(va % PAGE);
  if (from == NULL || *n + part > CODE_MOST) return false;
  u8 *const larger = realloc(*bytes, *n + part + 16);
  if (larger == NULL) return false;
  memcpy(larger + *n, from + va % PAGE, part);
  memset(larger + *n + part, 0, 16);
  *bytes = larger;
  *n += part;
  return true;
}
/** Whether it's the way scratch memory's surface is found: r0.5 without its low ten bits, a thread's number. */
static bool finds_scratch(const struct inst *i) {
  return i->op == OP_AND && i->lanes == 1 && i->src[0].file == GRF && !i->src[0].indirect && i->src[0].nr == 0 && i->src[0].sub == 20 && type_size(i->src[0].type) == 4 &&
         i->src[1].file == IMM && (i->src[1].imm & 0x3ff) == 0;
}
/** Whether an instruction may read r0.5, bytes 20 to 23 of the first register. (Messages with r0 for a header don't count.) */
static bool reads_scratch(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_BRANCH) return false;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file != GRF) continue;
    // (Registers by address: any.)
    if (o->indirect) return true;
    if (o->nr != 0 || o->sub >= 24) continue;
    const u32 size = type_size(o->type), width = o->width != 0 ? o->width : 1;
    for (u32 l = 0; l < i->lanes; l++) {
      const u32 from = o->sub + (l / width * o->vstride + l % width * o->hstride) * size;
      if (from < 24 && from + size > 20) return true;
    }
  }
  return false;
}
/** Whether an instruction writes all of r0.5, whichever lanes run. */
static bool replaces_scratch(const struct inst *i) {
  const struct operand *const o = &i->dst;
  if (i->form == FORM_SEND || i->form == FORM_BRANCH || !i->no_mask || (i->predicate != P_NONE && i->op != OP_SEL)) return false;
  if (o->file != GRF || o->indirect || o->nr != 0) return false;
  return o->sub <= 20 && o->sub + i->lanes * type_size(o->type) >= 24 && (i->lanes == 1 || o->hstride == 1);
}
/**
 * r0 is an ordinary register once it was written, and what's in r0.5 is something else then. Where that is so: past a write, up to where
 * somebody comes from who didn't pass one.
 */
struct replaced {
  bool now;
  /** Where those come to that didn't, further on. */
  u32 to[32], n;
  /** The last read that was thought to be of something else. */
  u32 read;
};
static void replaced_at(struct replaced *r, u32 at) {
  for (u32 k = 0; k < r->n; k++) r->now &= r->to[k] != at;
}
/** A jump. false: it goes back, to before such a read, from where r0.5 may be as it was at first. */
static bool replaced_jump(struct replaced *r, u32 at, u32 to) {
  if (r->now) return true;
  if (to <= at) return r->read == ONES || to > r->read;
  // (More than there's room for: from here on it's as if it were never written.)
  if (r->n == COUNT(r->to)) return false;
  r->to[r->n++] = to;
  return true;
}
static struct gpu_message message(const struct inst *i, u32 ip) {
  return (struct gpu_message){.ip = ip, .next = ip + i->bytes, .descriptor = i->descriptor, .extended = i->extended_in_a0 ? i->extended_from : i->extended,
                              .in_a0 = i->extended_in_a0,
                              .from = {i->src[0].nr, i->src[1].nr}, .many = (u8)FIELD(i->descriptor, 28, 25), .more = i->second_length,
                              .to = i->dst.nr, .back = (u8)FIELD(i->descriptor, 24, 20), .answers = i->dst.file == GRF, .lanes = i->lanes, .first = i->first,
                              .flag = i->flag, .fixed = !i->descriptor_in_a0 && (!i->extended_in_a0 || i->bindless) && i->predicate <= P_NORMAL && !i->ends,
                              .bindless = i->bindless, .predicated = i->predicate != P_NONE, .inverse = i->inverse, .no_mask = i->no_mask};
}
static struct gpu_target target(const struct inst *i, u32 ip) {
  struct gpu_target t = {.ip = ip, .ends = i->ends && !i->descriptor_in_a0 && !i->extended_in_a0};
  const u32 from[2] = {i->src[0].nr, i->src[1].nr}, many[2] = {FIELD(i->descriptor, 28, 25), i->second_length};
  for (int n = 0; n < 2; n++)
    for (u32 r = from[n]; r < from[n] + many[n]; r++)
      if (i->src[n].file == GRF && r < GRFS) t.reads[r / 64] |= BIT64(r % 64);
  return t;
}
/** How long a program is: to its last message, or past the furthest that's jumped to. 0: it isn't one that ends, or it's not known where it goes. */
static u32 length_of(struct card *c, const struct space *s, struct gpu_text *k) {
  u32 furthest = 0;
  // The target whose message began a row of nothing else, if there's one at hand: what follows it there is read, too, and the thread may end with it.
  struct gpu_target *row = NULL;
  struct replaced other = {.read = ONES};
  k->n = 0;
  k->atomics = k->scratch = k->numbered = false;
  k->messages_n = 0;
  k->targets[0].ip = k->targets[1].ip = ONES;
  for (u32 at = 0;;) {
    while (at + 16 > k->n)
      if (!more_code(c, s, k->at, &k->bytes, &k->n)) return 0;
    u32 words[4];
    struct inst i;
    memcpy(words, k->bytes + at, 16);
    if (eu_decode(words, &i) != NULL) return 0;
    replaced_at(&other, at);
    if (reads_scratch(&i)) {
      if (other.now) other.read = at;
      else if (finds_scratch(&i)) k->scratch = true;
      else k->numbered = true;
    }
    other.now |= replaces_scratch(&i);
    if (i.form == FORM_BRANCH) {
      if (i.op == OP_CALL || i.op == OP_CALLA || i.op == OP_RET || i.src[0].file != IMM) return 0;
      const i64 to[2] = {(i64)at + i.jip, (i64)at + i.uip};
      for (int n = 0; n < (i.op == OP_JMPI || i.op == OP_WHILE ? 1 : 2); n++) {
        if (to[n] < 0 || to[n] >= CODE_MOST || to[n] % 8 != 0) return 0;
        if (to[n] > furthest) furthest = (u32)to[n];
        k->numbered |= !replaced_jump(&other, at, (u32)to[n]);
      }
    }
    if (i.form == FORM_SEND && (i.function == TO_UGM || i.function == TO_TGM)) {
      const u32 op = i.descriptor & 63;
      k->atomics |= i.descriptor_in_a0 || (op >= 8 && op < 31);
    }
    if (i.form == FORM_SEND && i.function == TO_SAMPLER && k->messages_n < GPU_MESSAGES) k->messages[k->messages_n++] = message(&i, at);
    if (i.form == FORM_SEND && i.function == TO_RENDER) {
      const struct gpu_target t = target(&i, at);
      if (row != NULL) {
        for (int n = 0; n < 4; n++) row->reads[n] |= t.reads[n];
        row->ends = t.ends;
      } else if (k->targets[1].ip == ONES) {
        row = &k->targets[k->targets[0].ip != ONES];
        *row = t;
      }
    } else if (i.op != OP_SYNC) row = NULL;
    at += i.bytes;
    if (i.form == FORM_SEND && i.ends && at > furthest) return at;
  }
}
static bool same_code(struct card *c, const struct space *s, const struct gpu_text *k) {
  for (u32 done = 0; done < k->n;) {
    const u64 va = k->at + done;
    struct region_look l;
    bool writable, plain;
    space_look(c, s, va, &l);
    const u8 *const from = entry_look(c, l.pages != NULL ? l.pages[va / PAGE % 512] : l.large, va, l.pages == NULL, &writable, &plain);
    u32 part = PAGE - (u32)(va % PAGE);
    if (part > k->n - done) part = k->n - done;
    if (from == NULL || memcmp(from + va % PAGE, k->bytes + done, part) != 0) return false;
    done += part;
  }
  return true;
}
const struct gpu_text *gpu_text_at(struct gpu_texts *all, struct card *c, const struct space *s, u64 at) {
  at &= 0xffffffffffffull;
  struct gpu_text *const k = &all->texts[(at / 64 ^ at >> 16 ^ s->root >> 12) % TEXTS];
  if (k->at == at && k->root == s->root && k->n != 0 && same_code(c, s, k)) return k->good ? k : NULL;
  k->at = at;
  k->root = s->root;
  const u32 n = at % 8 == 0 ? length_of(c, s, k) : 0;
  k->good = n != 0;
  // (One that's none is known by what was read of it.)
  if (n != 0) {
    k->n = n;
    memset(k->bytes + n, 0, 16);
  }
  return k->good ? k : NULL;
}
