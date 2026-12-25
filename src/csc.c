// The card's security controller, as the machine meets it: a mailbox of the
// kind Intel's chipsets have for their management engine (HECI), whose
// firmware answers for one client, "MKHI". Linux's xe has the kernel's
// mei-gsc driver speak to it (xe_heci_gsc.c, drivers/misc/mei): it resets the
// link, greets, asks who's there and for versions; tables for fans and voltages
// ("late binding") would come by it, which this one refuses.
//
// Two rings of words, one each way: H_CB_WW takes the host's, ME_CB_RW gives
// the controller's; how far they are is in the upper half of H_CSR and
// ME_CSR_HA. It speaks version 2.0 of the bus's messages (a real one's is
// later, which would only have it use memory besides).
#include "gt.h"
#include <stdlib.h>
#include <string.h>

/** HECI2 is the drivers'; HECI1, the firmware's own, has only its state here. */
enum { HECI1 = 0x373000, HECI2 = 0x374000 };
enum { H_CB_WW = HECI2, H_CSR = HECI2 + 4, ME_CB_RW = HECI2 + 8, ME_CSR = HECI2 + 0xc };
/** Of both CSRs: an interrupt's enable, its cause, one for the other side, ready, reset. */
enum { IE = 1, IS = 2, IG = 4, READY = 8, RESET = 16 };
enum { SLOTS = 128, MOST = 512 + 4 };
/** Its one client's address, and how long a message to it may be. */
enum { MKHI = 8, MKHI_BYTES = 4096 };
static const u8 MKHI_ID[16] = {0xa2, 0xaf, 0xc2, 0xe2, 0x17, 0x38, 0x19, 0x4d, 0x9d, 0x95, 0x06, 0xb1, 0x6b, 0x58, 0x8a, 0x5d};

struct ring {
  u32 words[SLOTS];
  u8 written, read;
};
struct csc {
  struct ring in, out;
  u32 host;
  bool ready;
  /** Who's connected to MKHI at the host's side; 0: nobody. */
  u8 connected;
  /** What has come of a message to it, in pieces. */
  u8 message[MKHI_BYTES];
  u32 bytes;
  /** How many of MKHI's messages the host takes, and the answer that waits for that. */
  u32 let;
  u8 answer[28];
  u32 answer_bytes;
};

static u32 csr(const struct ring *r, u32 flags) { return (u32)SLOTS << 24 | (u32)r->written << 16 | (u32)r->read << 8 | flags; }
static void interrupt(struct card *c, bool more) {
  struct csc *s = c->csc;
  if (more) s->host |= IS;
  irq_csc(c, (s->host & IS) && (s->host & IE));
}

// ------------------------------------------------------ what it says

static void send(struct card *c, u8 client, u8 host, const void *data, u32 n) {
  struct csc *s = c->csc;
  const u32 words = 1 + (n + 3) / 4;
  if (words > SLOTS - (u8)(s->out.written - s->out.read)) return say(c, NOTE, "the security controller has more to say than the host reads");
  u32 w[1 + MOST / 4] = {client | (u32)host << 8 | n << 16 | BIT(31)};
  memcpy(w + 1, data, n);
  for (u32 i = 0; i < words; i++) s->out.words[s->out.written++ % SLOTS] = w[i];
  interrupt(c, true);
}
/** It takes another message of MKHI's. */
static void allow(struct card *c) { send(c, 0, 0, (const u8[8]){0x08, MKHI, c->csc->connected}, 8); }

/** MKHI's answer goes when the host has said that it takes one: Linux throws away what comes before. Only then may it send the next. */
static void answer(struct card *c) {
  struct csc *s = c->csc;
  if (s->answer_bytes == 0 || s->let == 0) return;
  s->let--;
  send(c, MKHI, s->connected, s->answer, s->answer_bytes);
  s->answer_bytes = 0;
  allow(c);
}

/** A message of the bus's own (hw.h's hbm_...). */
static void bus_message(struct card *c, const u8 *m, u32 n) {
  struct csc *s = c->csc;
  u8 a[36] = {(u8)(m[0] | 0x80)};
  switch (n >= 4 ? m[0] : 0) {
  case 0x01: // Start: it's not the host's version unless that's 2.0.
    a[1] = m[3] == 2 && m[2] == 0;
    a[3] = 2;
    return send(c, 0, 0, a, 4);
  case 0x02: // Stop.
    s->connected = 0;
    return send(c, 0, 0, a, 4);
  case 0x04: // Who's there: a bit an address.
    a[4 + MKHI / 8] = 1 << MKHI % 8;
    return send(c, 0, 0, a, 36);
  case 0x05: // What one is.
    a[1] = m[1];
    if (m[1] != MKHI) return a[2] = 1, send(c, 0, 0, a, 28);
    memcpy(a + 4, MKHI_ID, 16);
    a[20] = a[21] = 1;
    a[24] = MKHI_BYTES & 0xff;
    a[25] = MKHI_BYTES >> 8;
    return send(c, 0, 0, a, 28);
  case 0x06: // Connect.
    a[1] = m[1];
    a[2] = m[2];
    a[3] = m[1] != MKHI ? 1 : s->connected != 0 || m[2] == 0 ? 2 : 0;
    if (a[3] == 0) s->connected = m[2], s->bytes = s->let = s->answer_bytes = 0;
    send(c, 0, 0, a, 4);
    if (a[3] == 0) allow(c);
    return;
  case 0x07: // Disconnect.
    a[1] = m[1];
    a[2] = m[2];
    if (m[1] == MKHI && m[2] == s->connected) s->connected = 0;
    return send(c, 0, 0, a, 4);
  case 0x08: // The host takes one of MKHI's.
    if (m[1] == MKHI && m[2] == s->connected && s->connected != 0 && s->let < SLOTS) s->let++;
    return answer(c);
  default: say(c, UNKNOWN, "the security controller gets message %02x of the bus's, which isn't known here: no answer", m[0]);
  }
}
/** A message to MKHI: a group, a command, and what it's about (mkhi.h, mei_lb.c). It gives how long its answer is. */
static u32 mkhi_message(struct card *c, const u8 *m, u32 n) {
  u8 *a = c->csc->answer;
  if (n < 4) return 0;
  memset(a, 0, sizeof c->csc->answer);
  a[0] = m[0];
  a[1] = m[1] | 0x80;
  if (m[0] == 0xff && m[1] == 0x02) {
    // Three versions, of which it has one: 20.0.0.1000 (a guess).
    a[6] = 20;
    a[8] = 1000 & 0xff;
    a[9] = 1000 >> 8;
    return 28;
  }
  if (m[0] == 0x30 && m[1] == 0x12)
    say(c, NOTE, "the security controller is given a table for %s, and refuses it: there's nothing here that it would change",
        n > 4 && m[4] == 1 ? "fans" : "voltages");
  else say(c, UNKNOWN, "the security controller is asked %02x, %02x, which isn't known here: it refuses", m[0], m[1]);
  a[3] = 1;
  return 4;
}
/** The host rang: whatever is whole in its ring is taken out. */
static void look(struct card *c, void *arg) {
  struct csc *s = c->csc;
  while (s->in.written != s->in.read) {
    const u32 h = s->in.words[s->in.read % SLOTS], n = FIELD(h, 24, 16), words = 1 + (n + 3) / 4;
    if (words > SLOTS || n > MOST) {
      say(c, WRONG, "the security controller gets a message of %u bytes, more than its ring holds: it takes nothing more until a reset", n);
      s->ready = false;
      return;
    }
    if (words > (u8)(s->in.written - s->in.read)) break;
    u32 w[1 + MOST / 4];
    for (u32 i = 0; i < words; i++) w[i] = s->in.words[s->in.read++ % SLOTS];
    const u8 client = h & 0xff, host = h >> 8 & 0xff;
    if (client == 0) bus_message(c, (const u8 *)(w + 1), n);
    else if (client == MKHI && host == s->connected && s->connected != 0) {
      if (s->bytes + n > MKHI_BYTES) s->bytes = 0;
      memcpy(s->message + s->bytes, w + 1, n);
      s->bytes += n;
      if (h >> 31) {
        if (s->answer_bytes != 0)
          say(c, WRONG, "the security controller gets a message before it had let one come (flow control, 08): the answer to the last is lost");
        s->answer_bytes = mkhi_message(c, s->message, s->bytes);
        s->bytes = 0;
        if (s->answer_bytes == 0) allow(c);
        answer(c);
      }
    } else say(c, WRONG, "the security controller gets a message for client %u from %u, who aren't connected", client, host);
  }
  // There's room again.
  interrupt(c, true);
}
static void reset_done(struct card *c, void *arg) {
  c->csc->ready = true;
  interrupt(c, true);
}

// --------------------------------------------------------------- registers

static u32 host_csr_read(struct card *c, struct reg *r) { return csr(&c->csc->in, c->csc->host); }
static u32 host_csr_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct csc *s = c->csc;
  if ((now & RESET) && !(s->host & RESET)) {
    // Both rings are empty again, and nobody's ready until the controller says so.
    never(c, look, NULL);
    never(c, reset_done, NULL);
    s->in.written = s->in.read = s->out.written = s->out.read = 0;
    s->ready = false;
    s->connected = 0;
    s->host = (now & (IE | 1 << 5)) | RESET;
    later(c, 1 * MS, reset_done, NULL);
    irq_csc(c, false);
    return 0;
  }
  // (IS goes by writing it; IG is a bell, and isn't kept.)
  const u32 is = s->host & IS & ~now;
  s->host = (now & (IE | READY | RESET | 1 << 5)) | is;
  if ((now & IG) && s->ready && (s->host & READY)) {
    never(c, look, NULL);
    later(c, 50 * US, look, NULL);
  }
  irq_csc(c, (s->host & IS) && (s->host & IE));
  return 0;
}
static u32 word_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct ring *in = &c->csc->in;
  if ((u8)(in->written - in->read) >= SLOTS)
    return say(c, WRONG, "H_CB_WW (%x) is written, and the ring is full: H_CSR says how much is in it", r->at), 0;
  in->words[in->written++ % SLOTS] = now;
  return 0;
}
static u32 its_csr_read(struct card *c, struct reg *r) { return csr(&c->csc->out, c->csc->ready ? READY : 0); }
static u32 word_read(struct card *c, struct reg *r) {
  struct ring *out = &c->csc->out;
  return out->written == out->read ? ONES : out->words[out->read++ % SLOTS];
}

void csc_reset(struct card *c) {
  if (c->csc == NULL) return;
  never(c, look, NULL);
  never(c, reset_done, NULL);
  memset(c->csc, 0, sizeof *c->csc);
  c->csc->ready = true;
}
void csc_new(struct card *c) {
  c->csc = calloc(1, sizeof *c->csc);
  csc_reset(c);
  reg(c, H_CB_WW, "H_CB_WW", 0, ONES)->write = word_write;
  struct reg *r = reg(c, H_CSR, "H_CSR", 0, ONES);
  r->read = host_csr_read;
  r->write = host_csr_write;
  reg(c, ME_CB_RW, "ME_CB_RW", 0, 0)->read = word_read;
  reg(c, ME_CSR, "ME_CSR_HA", 0, 0)->read = its_csr_read;
  // How its firmware is, six words, of which few bits are known: it runs (5), and is done (bit 9); the second's bit 3 says that the
  // flash is locked for the machine (xe_nvm.c). They're a real card's, as Linux tells them (/sys/class/mei/mei0/fw_status). Intel's
  // driver for Windows reads the fifth for 200 ms, and gives the card up if it stays 0; Linux's never does.
  static const u32 is[6] = {0x345, 0x80210408, 0, 0, 0x80020001, 0};
  static const u16 at[6] = {0xc40, 0xc48, 0xc60, 0xc64, 0xc68, 0xc6c};
  static const char *const names[2][6] = {
      {"HECI1_FWSTS1", "HECI1_FWSTS2", "HECI1_FWSTS3", "HECI1_FWSTS4", "HECI1_FWSTS5", "HECI1_FWSTS6"},
      {"HECI2_FWSTS1", "HECI2_FWSTS2", "HECI2_FWSTS3", "HECI2_FWSTS4", "HECI2_FWSTS5", "HECI2_FWSTS6"}};
  for (u32 h = 0; h < 2; h++)
    for (u32 i = 0; i < 6; i++) reg(c, (h == 0 ? HECI1 : HECI2) + at[i], names[h][i], is[i], 0);
  // Its errors (xe_hw_error.c): none.
  reg(c, HECI1 + 0x118, "HEC_UNCORR_ERR_STATUS", 0, 0);
  reg(c, HECI1 + 0x124, "HEC_UNCORR_FW_ERR_DW0", 0, 0);
}
