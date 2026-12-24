// What GuC is asked, by registers and on its ring, but for contexts
// (guc_run.c) and SLPC (guc_slpc.c): the hardware's table, its own
// configuration, the rings, opt-ins, scheduling's policies, TLB
// invalidations, HuC, engine activity. Actions and their words are
// abi/guc_actions_abi.h's and guc_klvs_abi.h's, as Linux's xe sends them.
//
// A request (type 0) is answered with SUCCESS or FAILURE and its fence; a
// fast request (2) only if it fails, which is how Linux's xe_guc_ct.c has it
// (a failure there it takes for a dead channel, CT_DEAD). An event (1) from
// the host is never answered. What the real GuC 70.72.1 answered is from
// card-facts (results.md): 550e counts the KLVs it took, as 509 and 508 do;
// 7000 is done by an event 7001; 7002 it doesn't know (boots-1: failure 0x30).
#include "guc.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** How long an answer takes on the ring, and a TLB's invalidation (card-facts: 0.1 to 4 ms, by how much it had). */
enum { ANSWER = 10 * US, TLB = 100 * US };

void asked_ok(const struct asked *a, u32 data0) {
  if (a->type != REQUEST) return;
  const u32 w = 1u << 31 | SUCCESS << 28 | (data0 & 0x0fffffff);
  talk_send(a->u, uc_scaled(a->u, ANSWER), a->fence, &w, 1);
}
const char *asked_words_hex(const struct asked *a) {
  static char s[200];
  int at = 0;
  for (u32 i = 0; i < a->n && i < 16 && at < (int)sizeof s - 12; i++)
    at += snprintf(s + at, sizeof s - (size_t)at, "%s%x", i ? " " : "", i == 0 ? a->action : a->w[i]);
  if (a->n > 16) snprintf(s + at, sizeof s - (size_t)at, " ...");
  return s;
}
void asked_no(const struct asked *a, u32 error, const char *fmt, ...) {
  char why[300];
  va_list args;
  va_start(args, fmt);
  vsnprintf(why, sizeof why, fmt, args);
  va_end(args);
  say(a->u->c, WRONG, "%s refuses %s (error %x)%s: %s", uc_name(a->u), asked_words_hex(a), error,
      a->type == FAST_REQUEST ? ", which Linux takes for a dead channel" : "", why);
  if (a->type == EVENT) return;
  const u32 w = 1u << 31 | FAILURE << 28 | (error & 0xffff);
  talk_send(a->u, uc_scaled(a->u, ANSWER), a->fence, &w, 1);
}
bool asked_words(const struct asked *a, u32 least, u32 most) {
  if (a->n >= least && a->n <= most) return true;
  if (least == most)
    asked_no(a, E_PARAMETER, "it's %u words, and %x is %u (abi/guc_actions_abi.h)", a->n, a->action, least);
  else
    asked_no(a, E_PARAMETER, "it's %u words, and %x is %u to %u", a->n, a->action, least, most);
  return false;
}

// ------------------------------------------------------------ by registers

static void self_config(struct uc *u, const u32 *w) {
  struct card *c = u->c;
  // {key 31:16, words 15:0}, then a value of 1 or 2 words (abi/guc_actions_abi.h GUC_ACTION_HOST2GUC_SELF_CFG).
  const u32 key = w[1] >> 16, n = w[1] & 0xffff;
  static const u8 words[8] = {2, 2, 2, 2, 1, 2, 2, 1};
  if (key < 0x900 || key > 0x907) {
    // (0: it took none, which is how it says it doesn't know the key: xe_guc.c xe_guc_self_cfg, -ENOKEY.)
    say(c, WRONG, "%s is told its own configuration's key %x (508): it knows 900 to 907 (abi/guc_klvs_abi.h), and takes "
        "none", uc_name(u), key);
    return talk_mmio_answer(u, SUCCESS, 0);
  }
  if (n != words[key - 0x900]) {
    say(c, WRONG, "%s is told key %x with %u words (508, word 1 %08x): it has %u. It's refused", uc_name(u), key, n, w[1],
        words[key - 0x900]);
    return talk_mmio_answer(u, FAILURE, E_MALFORMED_KLV);
  }
  if (FIELD(w[0], 27, 16) != 0)
    say(c, UNKNOWN, "%s is told its configuration with %x in 508's bits 27:16, which Linux leaves 0", uc_name(u),
        FIELD(w[0], 27, 16));
  if (key <= 0x901)
    say(c, NOTE, "%s is told where memory-based interrupts are (%x): a B580's PF has them in registers", uc_name(u), key);
  if (u->ct_on && key >= 0x902)
    say(c, NOTE, "%s is told where its rings are while they're on: it goes on with those it has until they're switched "
        "on again", uc_name(u));
  u->config[key - 0x900] = n == 2 ? (u64)w[3] << 32 | w[2] : w[2];
  u->configured |= BIT(key - 0x900);
  talk_mmio_answer(u, SUCCESS, 1);
}

static void client_soft_reset(struct uc *u) {
  // What it knows of contexts, as after its own reset; it goes on running (xe_guc.c xe_guc_stop_prepare).
  run_reset(u);
  u->opt_in = 0;
}

void ask_mmio(struct uc *u, const u32 *w, u32 n) {
  struct card *c = u->c;
  const u32 action = w[0] & 0xffff;
  switch (action) {
  case 0x4100: {
    // GET_HWCONFIG: {address lo, hi, size}: all 0 asks for the size (xe_guc_hwconfig.c).
    u32 table[48 * 3], words;
    hwconfig_table(u, table, &words);
    if (w[1] == 0 && w[2] == 0 && w[3] == 0) return talk_mmio_answer(u, SUCCESS, words * 4);
    if (w[3] < words * 4) {
      say(c, WRONG, "%s is asked for the hardware's table into %u bytes (4100, word 3): it's %u. It's refused", uc_name(u),
          w[3], words * 4);
      return talk_mmio_answer(u, FAILURE, E_SIZE);
    }
    if (w[2] != 0 || w[1] % 4 != 0) {
      say(c, WRONG, "%s is asked for the hardware's table at %08x%08x: it's to be in the GGTT, at a whole word. It's refused",
          uc_name(u), w[2], w[1]);
      return talk_mmio_answer(u, FAILURE, E_GGTT);
    }
    if (!ggtt_write(c, w[1], table, words * 4, "GuC (the hardware's table)")) return talk_mmio_answer(u, FAILURE, E_GGTT);
    return talk_mmio_answer(u, SUCCESS, words * 4);
  }
  case 0x508: return self_config(u, w);
  case 0x4509: {
    if (w[1] > 1) {
      say(c, WRONG, "%s is told %u by CONTROL_CTB (4509, word 1): 1 switches its rings on, 0 off. It's refused", uc_name(u),
          w[1]);
      return talk_mmio_answer(u, FAILURE, E_PARAMETER);
    }
    const u32 e = talk_enable(u, w[1] == 1);
    return e ? talk_mmio_answer(u, FAILURE, e) : talk_mmio_answer(u, SUCCESS, 0);
  }
  case 0x5507:
    client_soft_reset(u);
    return talk_mmio_answer(u, SUCCESS, 0);
  default:
    say(c, UNKNOWN, "%s is asked %04x by registers: Linux asks only for the hardware's table (4100), its configuration "
        "(508), its rings (4509) and a soft reset (5507) so. It's refused as unknown (0x30)", uc_name(u), action);
    return talk_mmio_answer(u, FAILURE, E_UNKNOWN_ACTION);
  }
}

// ------------------------------------------------------------------ rings

static void opt_in(const struct asked *a) {
  struct uc *u = a->u;
  if (!asked_words(a, 4, 4)) return;
  const u32 at = a->w[1], hi = a->w[2], n = a->w[3];
  if (hi != 0 || n > 64) return asked_no(a, E_PARAMETER, "its KLVs are %u words at %08x%08x: in the GGTT, a few", n, hi, at);
  u32 k[64];
  if (n > 0 && !ggtt_read(u->c, at, k, n * 4, "GuC (opt-in KLVs)")) return asked_no(a, E_GGTT, "its KLVs aren't in the GGTT");
  u32 taken = 0;
  for (u32 i = 0; i < n;) {
    const u32 key = k[i] >> 16, len = k[i] & 0xffff;
    if (i + 1 + len > n) return asked_no(a, E_MALFORMED_KLV, "KLV %08x (word %u of them) goes past their end", k[i], i);
    if ((key == 0x4001 || key == 0x4003 || key == 0x4004) && len == 0) {
      if (key == 0x4003 && u->gt == 1)
        say(u->c, NOTE, "The media GuC is told to opt in to dynamic inhibition of context switches (4003), which it "
            "doesn't have on media engines (xe_guc.c supports_dynamic_ics)");
      u->opt_in |= BIT(key & 0xf);
      taken++;
    } else
      return asked_no(a, E_UNKNOWN_KEY, "it knows the opt-in KLVs 4001, 4003 and 4004, of no words (abi/guc_klvs_abi.h); "
                      "word %u is %08x", i, k[i]);
    i += 1 + len;
  }
  asked_ok(a, taken);
}

static void scheduling_policies(const struct asked *a) {
  struct uc *u = a->u;
  u32 taken = 0;
  for (u32 i = 1; i < a->n;) {
    const u32 key = a->w[i] >> 16, len = a->w[i] & 0xffff;
    if (i + 1 + len > a->n) return asked_no(a, E_MALFORMED_KLV, "KLV %08x (word %u) goes past the message's end", a->w[i], i);
    if (key != 0x1001) return asked_no(a, E_UNKNOWN_KEY, "it knows the policy 1001 (render and compute's yield), and word %u "
                                       "is %08x", i, a->w[i]);
    if (len != 2) return asked_no(a, E_MALFORMED_KLV, "1001 is 2 words (ms, %%), and word %u says %u", i, len);
    u->yield_ms = a->w[i + 1];
    u->yield_ratio = a->w[i + 2];
    if (u->yield_ratio > 100)
      return asked_no(a, E_PARAMETER, "word %u is a ratio of %u%%: at most 100", i + 2, u->yield_ratio);
    taken++;
    i += 1 + len;
  }
  asked_ok(a, taken);
}

static void tlb_done(struct uc *u, u32 seqno) { talk_event(u, 0, 0x7001, &seqno, 1); }
static void tlb(const struct asked *a) {
  struct uc *u = a->u;
  struct card *c = u->c;
  if (!asked_words(a, 3, 7)) return;
  const u32 seqno = a->w[1], op = a->w[2], type = op & 0xff, mode = FIELD(op, 15, 8);
  // {action, seqno, type 7:0 | mode 15:8 | flush 31 [, id, start lo, hi, log2(size) - 12]} (xe_guc_tlb_inval.c).
  if (op & 0x7fff0000u)
    return asked_no(a, E_PARAMETER, "word 2 is %08x: bits 30:16 are 0 (XE_GUC_TLB_INVAL_FLUSH_CACHE is 31)", op);
  if (mode > 1) return asked_no(a, E_PARAMETER, "word 2's mode (15:8) is %u: heavy (0) or lite (1)", mode);
  if (seqno == 0) say(c, NOTE, "%s is asked to invalidate TLBs with seqno 0, which Linux never sends (it asserts it)", uc_name(u));
  switch (type) {
  case 0:
  case 3:
    if (a->n != 3) return asked_no(a, E_PARAMETER, "a %s invalidation is 3 words", type == 0 ? "full" : "GGTT's");
    if (type == 0) tlb_forget(c, ONES, 0, ~0ull);
    else tlb_forget_ggtt(c);
    break;
  case 1:
  case 2: {
    if (a->n != 7) return asked_no(a, E_PARAMETER, "a ranged invalidation is 7 words");
    const u64 start = (u64)a->w[5] << 32 | a->w[4];
    const u32 order = a->w[6];
    if (order > 40) return asked_no(a, E_PARAMETER, "word 6 says 2^(%u+12) bytes", order);
    const u64 size = (u64)PAGE << order;
    if (start % size != 0)
      return asked_no(a, E_PARAMETER, "%llx bytes from %llx: the start is aligned to the size (xe_guc_tlb_inval.c "
                      "normalize_invalidation_range)", (unsigned long long)size, (unsigned long long)start);
    if (size > 2 * MIB && size < 16 * MIB)
      return asked_no(a, E_PARAMETER, "word 6 says %llx bytes: above 2 MiB it's 16 MiB at least", (unsigned long long)size);
    if (type == 1) {
      if (a->w[3] == 0 || a->w[3] >= (1u << 20)) return asked_no(a, E_PARAMETER, "word 3 is the ASID %u: 1 to 2^20 - 1", a->w[3]);
      tlb_forget(c, a->w[3], start, size);
    } else {
      struct space s;
      if (!run_context_space(u, a->w[3], &s))
        return asked_no(a, E_NOT_REGISTERED, "word 3 is context %u, which isn't registered", a->w[3]);
      say(c, UNKNOWN, "%s is asked to invalidate by context (type 2), which a B580 (has_ctx_tlb_inval: no) isn't asked; "
          "it does it by the context's address space", uc_name(u));
      tlb_forget(c, s.asid, start, size);
    }
    break;
  }
  default: return asked_no(a, E_PARAMETER, "word 2's type is %u: 0 full, 1 by ASID, 2 by context, 3 the GGTT's", type);
  }
  // The answer is an event, with the seqno (xe_guc_tlb_inval.c); also for TLB_INVALIDATION_SEQNO_INVALID (0x100000).
  if (a->type == REQUEST) asked_ok(a, 0);
  uc_later(u, uc_scaled(u, TLB), tlb_done, seqno);
}

static void huc_done(struct uc *u, u32 rsa) { huc_authenticate(u, rsa); }

static void activity(const struct asked *a) {
  struct uc *u = a->u;
  if (a->action == 0x550c) {
    if (!asked_words(a, 5, 5)) return;
    if (a->w[2] != 0 || a->w[4] != 0) return asked_no(a, E_GGTT, "its buffers are by the GGTT: words 2 and 4 are 0");
    u->activity_meta = a->w[1];
    u->activity_at = a->w[3];
  } else {
    if (!asked_words(a, 6, 6)) return;
    u->function_activity_n = a->w[1];
    u->function_activity_at = a->w[4];
    if (a->w[1] != 0 && a->w[1] != 1)
      say(u->c, NOTE, "%s is given engine activity for %u functions: without VFs there's 1", uc_name(u), a->w[1]);
  }
  // Its clock: GUC_PMTIMESTAMP's, 19.2 MHz.
  if (u->activity_meta != 0) {
    const u32 meta[4] = {19200000, 0, 0, 0};
    ggtt_write(u->c, u->activity_meta, meta, sizeof meta, uc_name(u));
  }
  asked_ok(a, 0);
}

void ask(struct uc *u, u16 fence, const u32 *w, u32 n) {
  struct card *c = u->c;
  const struct asked a = {u, fence, FIELD(w[0], 30, 28), w[0] & 0xffff, w, n};
  if (w[0] >> 31) {
    say(c, WRONG, "%s finds a message from itself on the ring to it (origin, bit 31 of %08x): it's ignored", uc_name(u), w[0]);
    return;
  }
  if (a.type != REQUEST && a.type != FAST_REQUEST && a.type != EVENT) {
    say(c, WRONG, "%s is sent %08x: of type %u, which only GuC sends. It's refused", uc_name(u), w[0], a.type);
    const u32 no = 1u << 31 | FAILURE << 28 | E_PROTOCOL;
    return talk_send(u, ANSWER, fence, &no, 1);
  }
  if (run_message(&a)) return;
  switch (a.action) {
  case 0x550e: return opt_in(&a);
  case 0x509: return scheduling_policies(&a);
  case 0x506: {
    if (!asked_words(&a, 2, 2)) return;
    u32 policies[24];
    if (!ggtt_read(c, a.w[1], policies, sizeof policies, "GuC (its policies)"))
      return asked_no(&a, E_GGTT, "word 1 (%08x) isn't a guc_policies in the GGTT", a.w[1]);
    if (policies[17] != 1) return asked_no(&a, E_PARAMETER, "its policies' is_valid is %u: 1", policies[17]);
    u->global_flags = policies[19];
    return asked_ok(&a, 0);
  }
  case 0x7000: return tlb(&a);
  case 0x7002:
    // (In guc_actions_abi.h, and Linux has it for the LMTT; a B580's GuC 70.72.1 refused it: card-facts boots-1.)
    say(c, NOTE, "%s doesn't know TLB_INVALIDATION_ALL (7002): a B580's GuC 70.72.1 refuses it as unknown", uc_name(u));
    if (a.type != EVENT) {
      const u32 no = 1u << 31 | FAILURE << 28 | E_UNKNOWN_ACTION;
      talk_send(u, uc_scaled(u, ANSWER), fence, &no, 1);
    }
    return;
  case 0x3003: return slpc_message(&a);
  case 0x3004:
    if (!asked_words(&a, 2, 2)) return;
    if (a.w[1] > 1) return asked_no(&a, E_PARAMETER, "word 1 is %u: 0 is the host's control of RC6, 1 GuC's", a.w[1]);
    u->gucrc = a.w[1];
    return asked_ok(&a, 0);
  case 0x4000: {
    if (!asked_words(&a, 2, 2)) return;
    if (u->gt == 0) return asked_no(&a, E_UNSUPPORTED, "HuC is the media GT's: the media GuC authenticates it");
    asked_ok(&a, 0);
    // (It takes a while; Linux waits up to 100 ms for HUC_KERNEL_LOAD_INFO: xe_huc.c xe_huc_auth.)
    uc_later(u, uc_scaled(u, 5 * MS), huc_done, a.w[1]);
    return;
  }
  case 0x550c:
  case 0x550d: return activity(&a);
  case 0x30:
    // LOG_BUFFER_FILE_FLUSH_COMPLETE: the host has read that part (xe_guc_capture.c __guc_capture_flushlog_complete).
    if (!asked_words(&a, 2, 2)) return;
    if (a.w[1] > 2) return asked_no(&a, E_PARAMETER, "word 1 is %u: the log's parts are 0 to 2 (enum guc_log_type)", a.w[1]);
    return asked_ok(&a, 0);
  case 0x40:
  case 0x302: return asked_ok(&a, 0);
  case 0x501:
  case 0x502: return asked_ok(&a, 0);
  case 0x6003: return run_fault_answer(&a);
  case 0x5507:
    client_soft_reset(u);
    return asked_ok(&a, 0);
  default: break;
  }
  say(c, UNKNOWN, "%s is asked %s, an action it isn't known to have here: it's refused as unknown (0x30)", uc_name(u),
      asked_words_hex(&a));
  if (a.type != EVENT) {
    const u32 no = 1u << 31 | FAILURE << 28 | E_UNKNOWN_ACTION;
    talk_send(u, uc_scaled(u, ANSWER), fence, &no, 1);
  }
}
