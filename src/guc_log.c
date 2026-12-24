// GuC's log: the buffer its parameters name (GUC_CTL_LOG_PARAMS), whose first
// page has a state for each of its three parts (abi/guc_log_abi.h: events, a
// crash's dump, what it captures of a hang). What GuC writes as its events is
// its own, and nobody here knows it: that part stays empty, so that what reads
// it finds nothing wrong, only nothing. What it captures when it resets an
// engine that hangs is the ADS's lists' registers, which it writes to the
// capture part as xe_guc_capture.c reads them, and then says so (8002).
#include "guc.h"
#include <stdlib.h>
#include <string.h>

enum { STATE_WORDS = 9, CAPTURE = 2, MOST_REGS = 1023 };

/** The parts' sizes, in the order of enum guc_log_type: events, crash, capture. */
static void sizes(const struct uc *u, u32 to[3]) {
  const u32 log = u->log_flags;
  const u32 unit = log & BIT(3) ? MIB : 4 * KIB, capture_unit = log & BIT(2) ? MIB : 4 * KIB;
  to[0] = (FIELD(log, 9, 6) + 1) * unit, to[1] = (FIELD(log, 5, 4) + 1) * unit;
  to[2] = (FIELD(log, 11, 10) + 1) * capture_unit;
}

void log_start(struct uc *u) {
  if (u->log_at == 0) return;
  u32 size[3], state[3][STATE_WORDS];
  sizes(u, size);
  memset(state, 0, sizeof state);
  for (int i = 0; i < 3; i++) state[i][4] = size[i];
  ggtt_write(u->c, u->log_at, state, sizeof state, uc_name(u));
}
void log_event(struct uc *u, const char *what) {}

/** A list's registers, {offset, value, flags, mask} each, with their values read; the engine's base is added for one
 *  of an instance. How many; 0 if there's no list. */
static u32 read_list(struct uc *u, u32 at, u32 base, u32 **regs) {
  *regs = NULL;
  u32 header;
  if (at == 0 || !ggtt_read(u->c, at, &header, 4, uc_name(u))) return 0;
  u32 n = header & 0xffff;
  if (n > MOST_REGS) {
    say(u->c, NOTE, "%s's capture list at %08x has %u registers, of which a capture has room for %u (its header's "
        "num_mmio_entries, 9:0): the rest isn't captured", uc_name(u), at, n, MOST_REGS);
    n = MOST_REGS;
  }
  if (n == 0) return 0;
  u32 *w = calloc(n, 16);
  if (w == NULL || !ggtt_read(u->c, at + 4, w, (u64)n * 16, uc_name(u))) {
    free(w);
    return 0;
  }
  for (u32 i = 0; i < n; i++) {
    // Offsets are the GT's own: below 0x40000 the media GT's are where its GSI is (xe_mmio.c adj_offset).
    u32 offset = w[i * 4] + base;
    if (offset < 0x40000) offset += u->base;
    const struct reg *r = reg_find(u->c, offset);
    const u32 flags = w[i * 4 + 2];
    // Of a steered one, the copy its flags name (GUC_REGSET_STEERING_GROUP 16:12, _INSTANCE 23:20).
    if (r == NULL) w[i * 4 + 1] = 0;
    else if ((flags & BIT(1)) && r->copies != NULL) w[i * 4 + 1] = r->copies[FIELD(flags, 16, 12) * 16 + FIELD(flags, 23, 20)];
    else w[i * 4 + 1] = peek(u->c, offset);
  }
  *regs = w;
  return n;
}

void log_capture(struct uc *u, const struct slot *s, const struct ctx *x) {
  struct card *c = u->c;
  if (u->log_at == 0 || u->capture_global == 0) return;
  // The lists are by guc_capture_list_class_type, where compute is render's; an instance's header has GuC's own class,
  // which is what Linux matches its queue's by (xe_guc_capture.c xe_guc_capture_get_matching_and_lock).
  const u32 list_class = s->class == 4 ? 0 : s->class == 5 ? 4 : s->class;
  if (list_class >= 6) return;
  u32 *regs[3];
  const u32 n[3] = {read_list(u, u->capture_global, 0, &regs[0]), read_list(u, u->capture_class[list_class], 0, &regs[1]),
                    read_list(u, u->capture_instance[list_class], ENGINE[s->e].base, &regs[2])};
  // A group of three captures: global, class, instance (struct guc_state_capture_group_t).
  const u32 bytes = 8 + 3 * 20 + (n[0] + n[1] + n[2]) * 16;
  u32 *out = calloc(bytes / 4, 4);
  u32 size[3], state[STATE_WORDS], status = 0;
  sizes(u, size);
  const u32 state_at = u->log_at + CAPTURE * STATE_WORDS * 4, data_at = u->log_at + PAGE + size[0] + size[1];
  if (out == NULL || !ggtt_read(c, state_at, state, sizeof state, uc_name(u))) goto done;
  u32 *o = out;
  *o++ = 0, *o++ = 3;
  for (u32 t = 0; t < 3; t++) {
    *o++ = 0;
    *o++ = t | (t == 2 ? s->class : t == 1 ? list_class : 0u) << 4 | (t == 2 ? s->instance : 0u) << 8;
    *o++ = t == 2 ? (u32)x->lrc[0] & 0xfffff000 : ONES;
    *o++ = t == 2 ? x->id : ONES;
    *o++ = n[t];
    if (n[t] > 0) memcpy(o, regs[t], n[t] * 16);
    o += n[t] * 4;
  }
  // A ring of bytes: from write_ptr to read_ptr, which the host moves (xe_guc_capture.c __guc_capture_process_output).
  u32 rd = state[2], wr = state[3];
  const u32 ring = size[2];
  if (rd >= ring || rd % 4 != 0 || wr >= ring || wr % 4 != 0) {
    say(c, UNKNOWN, "%s's capture buffer's read_ptr is %x and write_ptr %x, of a buffer of %x bytes: nobody knows what GuC "
        "does then; here it starts again at 0", uc_name(u), rd, wr, ring);
    rd = wr = 0;
  }
  const u32 used = wr >= rd ? wr - rd : ring - rd + wr;
  if (bytes + 4 > ring - used) {
    say(c, NOTE, "%s has no room for what it captured of %s (%u bytes; %u of %u aren't read yet): it says so (8002, "
        "NOSPACE), and Linux has no GuC capture of it", uc_name(u), ENGINE[s->e].name, bytes, used, ring);
    status = 1;
  } else {
    const u32 first = ring - wr < bytes ? ring - wr : bytes;
    ggtt_write(c, data_at + wr, out, first, uc_name(u));
    if (first < bytes) ggtt_write(c, data_at, (u8 *)out + first, bytes - first, uc_name(u));
    wr = (wr + bytes) % ring;
  }
  // write_ptr and sampled_write_ptr, and FLUSH_TO_FILE.
  state[3] = state[5] = wr;
  state[7] |= 1;
  ggtt_write(c, state_at, state, sizeof state, uc_name(u));
done:
  talk_event(u, 0, 0x8002, &status, 1);
  free(out);
  for (int t = 0; t < 3; t++) free(regs[t]);
}
