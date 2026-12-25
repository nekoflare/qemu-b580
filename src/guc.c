// GuC: the GT's microcontroller, which schedules its engines. It isn't run
// here (unless --ucode says so: guc_ucode.c): what's loaded into it is checked as its boot ROM checks it (where it
// came from, where it goes, its header, WOPCM's split, its signature as far
// as one can tell without Intel's key), and then it's done as GuC does it.
// This file has its registers, its boot ROM, HuC's DMA and resets; the rest
// is in guc_*.c (guc.h says where).
//
// The boot is as a B580's GuC 70.72.1 was measured at 400 MHz (card-facts,
// boots-2): DMA_CTRL's START goes off after 1.1 ms; GUC_STATUS is 00000072
// at 13 ms, 00000086 at 33, 80000534 at 35 (it reads the hardware's table),
// 80000634 at 43 and 8002f034 (running) at 44. At another clock it's
// quicker or slower by as much (xe_guc.c: "no more than 20ms ... at maximum
// frequency").
#include "guc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** Files whose code is known (what's moved: the header and the code), and their signatures'. */
static const struct known {
  const char *name;
  u32 version, bytes;
  const char *code, *signature;
} KNOWN[] = {
    {"GuC 70.72.1", 70 << 16 | 72 << 8 | 1, 128 + 385344,
     "f9d853987decb17fd303f144123f74c5479ef93a2fa6e475b325fc1e0d4bc513",
     "8267719b19a0c12ee77fcea3c81cf809940089027f7d2c47a6c7fbfd1db7ee4d"},
    {"HuC 8.2.10", 8 << 16 | 2 << 8 | 10, 128 + 579776,
     "54543d6ab2230c684d008b5f950c272f3d70956d7cad971c9ce38cd3f56abe5c",
     "6f1e5b9e80da497a2f70c487f7f51f2998544685de692c3016344b5ab1cd0579"},
};
/** The CSS header's (abi/uc_fw_abi.h): module type, header's size, key's, modulus', exponent's, all of it, in words. */
enum { CSS_TYPE = 0, CSS_HEADER = 1, CSS_VENDOR = 4, CSS_SIZE = 6, CSS_KEY = 7, CSS_MODULUS = 8, CSS_EXPONENT = 9,
       CSS_VERSION = 16, CSS_PRIVATE = 30, CSS_UKERNEL_INFO = 31 };
/** A B580's in ukernel_info (31:16); a production key (15:8). Lunar Lake's is 0x60, Panther Lake's 0x70, DG2's 0x3052. */
enum { DEVICE = 0x0061, PRODUCTION = 0x01 };
/** DMA_CTRL's bits (regs/xe_guc_regs.h). */
enum { START_DMA = BIT(0), UOS_MOVE = BIT(4), HUC_UKERNEL = BIT(9) };
/** WOPCM is 8 MiB (xe_wopcm.c, Lunar Lake and after), of which its end is the hardware's contexts'. */
enum { WOPCM = 8 << 20, WOPCM_CONTEXTS = 36 << 10, GUC_RESERVED = 16 << 10, GUC_STACK = 8 << 10, HUC_RESERVED = 16 << 10 };

// ----------------------------------------------------------------- helpers

struct uc *uc_of(struct card *c, int gt) { return &c->guc->uc[gt]; }
const char *uc_name(struct uc *u) { return u->gt == 0 ? "GuC" : "The media GuC"; }
u32 uc_get(struct uc *u, u32 at) { return peek(u->c, u->base + at); }
void uc_set(struct uc *u, u32 at, u32 v) { poke(u->c, u->base + at, v); }

u64 uc_scaled(struct uc *u, u64 ns) {
  // MTL_MIRROR_TARGET_WP1 8:0: the clock as it is, in 50/3 MHz (gt.c's).
  const struct reg *r = reg_find(u->c, u->base + 0xc60);
  const u32 mhz = r != NULL && (r->value & 0x1ff) != 0 ? (r->value & 0x1ff) * 50 / 3 : 400;
  return ns * 400 / (mhz < 100 ? 100 : mhz);
}

struct pending {
  struct uc *u;
  void (*f)(struct uc *u, u32 arg);
  u32 arg, generation;
};
static void pending_due(struct card *c, void *arg) {
  struct pending p = *(struct pending *)arg;
  free(arg);
  if (p.generation == p.u->generation) p.f(p.u, p.arg);
}
void uc_later(struct uc *u, u64 ns, void (*f)(struct uc *u, u32 arg), u32 arg) {
  struct pending *p = malloc(sizeof *p);
  *p = (struct pending){u, f, arg, u->generation};
  later(u->c, ns, pending_due, p);
}

void uc_status(struct uc *u, u32 rom, u32 kernel, u32 more) {
  u->status = more | (kernel & 0xff) << 8 | (rom & 0x7f) << 1;
  uc_set(u, 0xc000, u->status);
}
void uc_dies(struct uc *u, const char *why) {
  if (!u->running) return;
  say(u->c, WRONG, "%s stops: %s. Nothing more is answered; only a reset (GDRST) brings it back", uc_name(u), why);
  u->running = false;
  u->generation++;
}

// ------------------------------------------------------------- the boot ROM

/** What's moved, read where it came from: the header and the code; NULL, and said, if it can't be. */
static u8 *moved(struct uc *u, u32 from, u32 bytes) {
  u8 *image = malloc(bytes);
  if (!ggtt_read(u->c, from, image, bytes, u->gt == 0 ? "GuC's DMA" : "the media GuC's DMA")) {
    free(image);
    return NULL;
  }
  return image;
}

static void hex32(const u8 *d, char out[65]) {
  for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
}
/** Whether it's signed, as far as can be told: 1 yes; 0 known to be wrong (said); -1 taken on trust. hash: SHA-256 of what's moved. */
static int signed_right(struct uc *u, const char *what, const u32 *header, u32 bytes, const u8 hash[32], const u8 *sig,
                        const u8 *after) {
  // A signature is a number below the modulus that looks random: one of a few bytes repeated isn't one.
  int distinct = 0;
  u8 seen[256] = {0};
  for (int i = 0; i < KEY_BYTES; i++) distinct += !seen[sig[i]]++;
  if (distinct < 16) {
    say(u->c, WRONG, "%s's signature (at the address it's given) is %d bytes repeated, not one: it's refused (0x50). The "
        "key follows the code in the file (xe_uc_fw.c xe_uc_fw_rsa_offset)", what, distinct);
    return 0;
  }
  for (u32 i = 0; i < COUNT(KNOWN); i++) {
    if (KNOWN[i].version != header[CSS_VERSION]) continue;
    u8 d[32];
    char code[65], signature[65];
    hex32(hash, code);
    sha256(sig, KEY_BYTES, d);
    hex32(d, signature);
    if (bytes != KNOWN[i].bytes || strcmp(code, KNOWN[i].code) != 0) {
      say(u->c, WRONG, "%s says it's %s, and what's moved isn't that file's code (its SHA-256 is %.16s...): its signature "
          "can't be right for it, and it's refused (0x50)", what, KNOWN[i].name, code);
      return 0;
    }
    if (strcmp(signature, KNOWN[i].signature) != 0) {
      say(u->c, WRONG, "%s is %s, and what it's told is its signature isn't: it's refused (0x50). It's the %d bytes after "
          "the code in the file", what, KNOWN[i].name, KEY_BYTES);
      return 0;
    }
    return 1;
  }
  // In a file it follows the code. Whoever has the file moved as it is, and tells of another, tells of the wrong one; but Intel's driver
  // for Windows has the two apart, which is the same to the boot ROM: what follows is no signature then.
  int others = 0;
  memset(seen, 0, sizeof seen);
  if (after != NULL)
    for (int i = 0; i < KEY_BYTES; i++) others += !seen[after[i]]++;
  if (others >= 128 && memcmp(after, sig, KEY_BYTES) != 0) {
    say(u->c, WRONG, "%s's signature (at the address it's given) isn't what follows its code where it was moved from: "
        "it's refused (0x50)", what);
    return 0;
  }
  say(u->c, NOTE, "%s %u.%u.%u isn't a file whose code is known here: its signature is taken on trust%s", what,
      header[CSS_VERSION] >> 16, header[CSS_VERSION] >> 8 & 0xff, header[CSS_VERSION] & 0xff,
      after != NULL && memcmp(after, sig, KEY_BYTES) != 0 ? " (it isn't what follows the code where that was moved from, as in the file)" : "");
  return -1;
}
/** What follows the code where it came from (the key, if it was moved as the file has it); false if that isn't mapped. */
static bool what_follows(struct uc *u, u32 at, u8 to[KEY_BYTES]) {
  struct card *c = u->c;
  return (ggtt_entry_read(c, at / PAGE) & 1) && (ggtt_entry_read(c, (at + KEY_BYTES - 1) / PAGE) & 1) &&
         ggtt_read(c, at, to, KEY_BYTES, uc_name(u));
}

/** Of the header: 0 if it's one this ROM takes, else the boot ROM's status. */
static u32 header_right(struct uc *u, const char *what, const u32 *h, u32 copied) {
  struct card *c = u->c;
  const u32 key = h[CSS_KEY], modulus = h[CSS_MODULUS], exponent = h[CSS_EXPONENT];
  if (h[CSS_TYPE] != 6 || h[CSS_VENDOR] != 0x8086) {
    say(c, WRONG, "%s isn't moved from a CSS header (its module type is %x, its vendor %x: 6 and 8086): the boot ROM "
        "finds no key (0x13). xe_uc_fw.c parse_css_header; HuC's is at the CPD entry \"huc_fw\"", what, h[CSS_TYPE],
        h[CSS_VENDOR]);
    return ROM_NO_KEY;
  }
  if (key != KEY_WORDS || modulus != KEY_WORDS || exponent != 1 || h[CSS_HEADER] != 32 + key + modulus + exponent) {
    say(c, WRONG, "%s's header has a key of %u words, a modulus of %u and an exponent of %u in %u (96, 96, 1 in 225): "
        "it isn't a B580's, and the boot ROM finds no key (0x13)", what, key, modulus, exponent, h[CSS_HEADER]);
    return ROM_NO_KEY;
  }
  if (h[CSS_UKERNEL_INFO] >> 16 != DEVICE) {
    say(c, WRONG, "%s is built for another GPU (its ukernel_info is %08x: a B580's is 0061xxxx, bmg_*.bin): the boot ROM "
        "has no key for it (0x13)", what, h[CSS_UKERNEL_INFO]);
    return ROM_NO_KEY;
  }
  if (FIELD(h[CSS_UKERNEL_INFO], 15, 8) != PRODUCTION) {
    say(c, WRONG, "%s isn't signed with a production key (ukernel_info %08x), and this is a production part: the boot "
        "ROM refuses it (0x2b)", what, h[CSS_UKERNEL_INFO]);
    return 0x2b;
  }
  if (h[CSS_SIZE] <= h[CSS_HEADER] || h[CSS_SIZE] > (8u << 20) / 4) {
    say(c, WRONG, "%s's header says it's %u words, of which %u are the header: the boot ROM finds no key (0x13)", what,
        h[CSS_SIZE], h[CSS_HEADER]);
    return ROM_NO_KEY;
  }
  const u32 code = (h[CSS_SIZE] - h[CSS_HEADER]) * 4;
  if (copied != 128 + code) {
    say(c, WRONG, "DMA_COPY_SIZE is %x for %s, whose header and code are %x bytes: %s, and its hash isn't its "
        "signature's (0x50). xe_uc_fw.c uc_fw_xfer: sizeof(struct uc_css_header) + ucode_size", copied, what, 128 + code,
        copied < 128 + code ? "not all of its code is there" : "more is moved than its code");
    return ROM_RSA_FAILED;
  }
  return 0;
}

static void boot_rom_ends(struct uc *u, u32 rom) {
  uc_status(u, rom, 0, rom == ROM_RSA_FAILED ? 1u << 30 : 0);
}
static void kernel_reads_table(struct uc *u, u32 unused) {
  uc_set(u, 0xc010, 0x80000001);
  uc_status(u, ROM_PROD_KEY, KERNEL_HWCONFIG_START, 1u << 31);
}
static void kernel_read_table(struct uc *u, u32 unused) {
  uc_status(u, ROM_PROD_KEY, KERNEL_HWCONFIG_DONE, 1u << 31);
}
static void kernel_starts(struct uc *u, u32 unused) {
  const u32 error = start_kernel(u);
  if (error != 0) {
    uc_status(u, ROM_PROD_KEY, error, 1u << 31);
    return;
  }
  u->running = true;
  uc_status(u, ROM_PROD_KEY, KERNEL_READY, 1u << 31 | 2u << 16);
  log_start(u);
}
static void ucode_starts(struct uc *u, u32 unused) { ucode_start(u); }
/** What it's at, as was seen of it: the boot ROM's steps, which Linux doesn't know the names of (0x39, 0x43). */
static void rom_at(struct uc *u, u32 status) {
  u->status = status;
  uc_set(u, 0xc000, status);
}

/** GuC's DMA, which the boot ROM takes from there: START_DMA with UOS_MOVE. */
static void guc_moved(struct uc *u) {
  struct card *c = u->c;
  const char *what = u->gt == 0 ? "GuC's firmware" : "The media GuC's firmware";
  const u32 from = uc_get(u, 0xc300), to = uc_get(u, 0xc308), size = uc_get(u, 0xc310);
  const u32 rsa = uc_get(u, 0xc200);
  u32 rom = 0;
  // WOPCM: xe_wopcm.c __check_layout. (It's locked here, as the card's own firmware left it.)
  const u32 base = u->wopcm_offset & 0xffffc000, room = u->wopcm_size & 0xfffff000;
  if (!(u->wopcm_offset & 1) || !(u->wopcm_size & 1) || base >= WOPCM - WOPCM_CONTEXTS ||
      room > WOPCM - WOPCM_CONTEXTS - base) {
    say(c, WRONG, "%s is loaded, and WOPCM isn't split (DMA_GUC_WOPCM_OFFSET %08x, GUC_WOPCM_SIZE %08x): the boot ROM "
        "fails (0x74). xe_wopcm.c", uc_name(u), u->wopcm_offset, u->wopcm_size);
    rom = ROM_WOPCM_FAILED;
  } else if (size + GUC_RESERVED + GUC_STACK > room) {
    say(c, WRONG, "%s is %u bytes, and GuC's part of WOPCM is %u, less its reserved 24 KiB: the boot ROM fails (0x74)",
        what, size, room);
    rom = ROM_WOPCM_FAILED;
  } else if (to != 0x2000) {
    say(c, WRONG, "%s is moved to %x in WOPCM: the boot ROM wants it at 2000, below which is its stack, and fails "
        "(0x75). xe_guc.c __xe_guc_upload", what, to);
    rom = ROM_LOADLOC_FAILED;
  }
  u32 header[32] = {0};
  u8 *image = rom == 0 && size >= 128 && size <= (8u << 20) ? moved(u, from, size) : NULL;
  if (rom == 0 && image == NULL) {
    if (size < 128 || size > (8u << 20))
      say(c, WRONG, "DMA_COPY_SIZE is %x for %s: not even its header is moved; the boot ROM finds no key (0x13)", size,
          what);
    rom = ROM_NO_KEY;
  }
  if (image != NULL) {
    memcpy(header, image, 128);
    uc_set(u, 0xc014, header[CSS_UKERNEL_INFO] | 1);
    rom = header_right(u, what, header, size);
  }
  int good = 0;
  if (rom == 0) {
    u8 sig[KEY_BYTES], after[KEY_BYTES], hash[32];
    const bool there = ggtt_read(c, rsa, sig, KEY_BYTES, "GuC's boot ROM (UOS_RSA_SCRATCH(0))");
    sha256(image, size, hash);
    good = there ? signed_right(u, what, header, size, hash, sig, what_follows(u, from + size, after) ? after : NULL) : 0;
    if (!good) rom = ROM_RSA_FAILED;
  }
  // Only a file that's known is run: what's not known isn't let near the translator, and its code may begin elsewhere.
  u->own = rom == 0 && u->ucode != NULL && (good == 1 || (good == -1 && c->o.ucode_any));
  if (u->own) ucode_loaded(u, image, size);
  else if (rom == 0 && u->ucode != NULL)
    say(c, UNKNOWN, "%s isn't the one --ucode runs (70.72.1; --ucode=any runs others): what it does is done here in its place", what);
  free(image);
  memcpy(u->header, header, sizeof header);
  u->loaded_from = from;
  u->loaded_bytes = size;

  // What the status says when (at 400 MHz), and where it ends if it fails.
  const u32 fails_at = rom == ROM_RSA_FAILED ? 33 : 13;
  uc_later(u, uc_scaled(u, 13 * MS), rom_at, 0x00000072);
  if (rom != 0) {
    uc_later(u, uc_scaled(u, fails_at * MS) + 1, boot_rom_ends, rom);
    return;
  }
  uc_later(u, uc_scaled(u, 33 * MS), rom_at, 0x00000086);
  if (u->own) {
    uc_later(u, uc_scaled(u, 35 * MS), ucode_starts, 0);
    return;
  }
  uc_later(u, uc_scaled(u, 35 * MS), kernel_reads_table, 0);
  uc_later(u, uc_scaled(u, 43 * MS), kernel_read_table, 0);
  uc_later(u, uc_scaled(u, 44 * MS), kernel_starts, 0);
}

/**
 * What GuC finds of HuC in its registers: c0c8, HuC's ukernel_info with bit 0 set, as c014 has GuC's; and from c140 on, twelve
 * words that its kernel keeps when it starts, and gives the boot ROM with HuC's signature. Seen by running it (guc_ucode.c). That
 * those are the SHA-384 of what was moved, by the DMA, is a guess, but it is what the signature is of; their order is one, too.
 */
static void huc_found(struct uc *u, const u8 *image, u32 size) {
  u32 hash[12] = {0};
  if (image != NULL) sha384(image, size, (u8 *)hash);
  uc_set(u, 0xc0c8, image != NULL ? u->huc_header[CSS_UKERNEL_INFO] | 1 : 0);
  for (u32 i = 0; i < COUNT(hash); i++) uc_set(u, 0xc140 + i * 4, hash[i]);
}
/** HuC's DMA, from the media GuC's registers: START_DMA with HUC_UKERNEL, to 0 in WOPCM (xe_huc.c xe_huc_upload). */
static void huc_moved(struct uc *u) {
  struct card *c = u->c;
  const u32 from = uc_get(u, 0xc300), to = uc_get(u, 0xc308), size = uc_get(u, 0xc310);
  u->huc_moved = false;
  if (u->gt == 0) {
    say(c, WRONG, "HuC is moved by the main GT's DMA: HuC is the media GT's (MEDIA_GT + c314), and nothing happens");
    return;
  }
  huc_found(u, NULL, 0);
  if (to != 0)
    say(c, WRONG, "HuC is moved to %x in WOPCM: it goes to 0 (xe_huc.c xe_huc_upload), and isn't found there", to);
  if (size + HUC_RESERVED > (u->wopcm_offset & 0xffffc000))
    say(c, WRONG, "HuC is %u bytes, which don't fit below GuC's part of WOPCM (%x): xe_wopcm.c", size,
        u->wopcm_offset & 0xffffc000);
  u8 *image = size >= 128 && size <= (8u << 20) ? moved(u, from, size) : NULL;
  if (image == NULL) return;
  memcpy(u->huc_header, image, 128);
  const u32 rom = header_right(u, "HuC's firmware", u->huc_header, size);
  // Its signature is checked when GuC is asked to (AUTHENTICATE_HUC): the code's hash is kept for then.
  u->huc_moved = rom == 0 && to == 0;
  u->huc_from = from;
  u->huc_bytes = size;
  if (u->huc_moved) sha256(image, size, u->huc_hash);
  if (to == 0) huc_found(u, image, size);
  free(image);
}

u32 huc_authenticate(struct uc *u, u32 rsa) {
  struct card *c = u->c;
  if (u->gt == 0) {
    say(c, WRONG, "GuC is asked to authenticate HuC (4000), which is the media GT's: the media GuC is to be asked");
    return E_UNSUPPORTED;
  }
  if (u->huc_good) return 0;
  if (!u->huc_moved) {
    say(c, WRONG, "The media GuC is asked to authenticate HuC (4000), and none was moved since its reset (xe_huc.c "
        "xe_huc_upload, before GuC's): HUC_KERNEL_LOAD_INFO stays 0");
    return 0;
  }
  u8 sig[KEY_BYTES], after[KEY_BYTES];
  if (!ggtt_read(c, rsa, sig, KEY_BYTES, "the media GuC (HuC's signature)")) return 0;
  const int good = signed_right(u, "HuC's firmware", u->huc_header, u->huc_bytes, u->huc_hash, sig,
                                what_follows(u, u->huc_from + u->huc_bytes, after) ? after : NULL);
  if (good) {
    u->huc_good = true;
    poke(c, u->base + 0xc1dc, 1);
  }
  return 0;
}

static void dma_done(struct uc *u, u32 flags) {
  u->dma_busy = false;
  uc_set(u, 0xc314, uc_get(u, 0xc314) & ~START_DMA);
}

static u32 dma_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct uc *u = r->arg;
  if (!(now & START_DMA) && (old & START_DMA)) {
    say(c, UNKNOWN, "%s's DMA_CTRL has START_DMA taken back while it moves: it goes on (Linux waits until it's 0)",
        uc_name(u));
    return now | START_DMA;
  }
  if (!(now & START_DMA) || (old & START_DMA)) return now;
  const bool guc = now & UOS_MOVE, huc = now & HUC_UKERNEL;
  if (guc == huc) {
    say(c, WRONG, "%s's DMA is started with DMA_CTRL %x: UOS_MOVE (bit 4) moves GuC, HUC_UKERNEL (bit 9) HuC, one of them; "
        "nothing is moved", uc_name(u), now);
    uc_later(u, 10 * US, dma_done, 0);
    return now;
  }
  // (0 is the GGTT as well: Intel's driver for Windows has the firmware there, by the GGTT's entries, and says 0. Linux says 8.)
  const u32 from = FIELD(uc_get(u, 0xc304), 20, 16);
  if ((from != 8 && from != 0) || FIELD(uc_get(u, 0xc30c), 20, 16) != 7) {
    say(c, WRONG, "%s's DMA goes from address space %u to %u: it's from the GGTT (8, DMA_ADDR_0_HIGH 20:16) to WOPCM (7, "
        "DMA_ADDR_1_HIGH); nothing is moved", uc_name(u), FIELD(uc_get(u, 0xc304), 20, 16), FIELD(uc_get(u, 0xc30c), 20, 16));
    uc_later(u, 10 * US, dma_done, 0);
    return now;
  }
  if (uc_get(u, 0xc304) & 0xffff)
    say(c, WRONG, "%s's DMA is from %04x%08x: the GGTT is 4 GiB, and what's moved is at %08x", uc_name(u),
        uc_get(u, 0xc304) & 0xffff, uc_get(u, 0xc300), uc_get(u, 0xc300));
  if (guc && !u->in_reset) {
    say(c, WRONG, "%s is loaded while it runs: its boot ROM only takes it out of reset (GDRST bit 3; xe_guc.c "
        "xe_guc_reset), and nothing happens", uc_name(u));
    uc_later(u, uc_scaled(u, 1100 * US), dma_done, 0);
    return now;
  }
  u->dma_busy = true;
  if (guc) {
    // (Before it's done, so that a reset in the meantime makes all of it of no account.)
    u->generation++;
    u->in_reset = false;
    // GuC's own preparation, which Linux does before (xe_guc.c guc_prepare_xfer): what isn't so is said.
    const struct reg *pm = reg_find(c, 0x13816c), *mask = reg_find(c, u->base + 0xa168);
    if (pm != NULL && !(pm->value & 1))
      say(c, NOTE, "%s is loaded with GT_PM_CONFIG's doorbells off (13816c bit 0): it has none (xe_guc.c guc_prepare_xfer)",
          uc_name(u));
    if (mask != NULL && (mask->value & BIT(9)))
      say(c, WRONG, "%s is loaded with ARAT's interrupt masked (PMINTRMSK bit 9): it has no timer, so time slices and "
          "preemption's timeouts never end (xe_guc.c guc_prepare_xfer: \"Make sure GuC receives ARAT interrupts\")",
          uc_name(u));
    const u32 shim = uc_get(u, 0xc064);
    if ((shim & 0x0f008602) != 0x03008602)
      say(c, NOTE, "%s is loaded with GUC_SHIM_CONTROL %08x: Linux has 03008602 for a B580 (its read caches, MIA's clock "
          "gating, MOCS index 3: xe_guc.c guc_prepare_xfer); what GuC reads may be slower", uc_name(u), shim);
    guc_moved(u);
  } else
    huc_moved(u);
  uc_later(u, uc_scaled(u, 1100 * US), dma_done, 0);
  return now;
}

// ---------------------------------------------------------------- registers

static u32 locked_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct uc *u = r->arg;
  u32 *kept = r->at - u->base == 0xc050 ? &u->wopcm_size : &u->wopcm_offset;
  if (*kept & 1) {
    if ((now & ~1u) != (*kept & ~1u))
      say(c, NOTE, "%s (%x) is written %x, and it's locked at %x: it stays (xe_wopcm.c uses what's there)", r->name, r->at,
          now, *kept);
    return *kept;
  }
  *kept = now | 1;
  return *kept;
}
static u32 kept_read(struct card *c, struct reg *r) {
  struct uc *u = r->arg;
  return r->at - u->base == 0xc050 ? u->wopcm_size : u->wopcm_offset;
}
static u32 host_interrupt_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct uc *u = r->arg;
  if (!u->running) {
    say(c, u->in_reset || u->dma_busy ? NOTE : WRONG, "%s is rung (%s), and it doesn't run: nobody hears it", uc_name(u),
        r->name);
    return 0;
  }
  if (u->own) ucode_rung(u);
  else talk_look(u);
  return 0;
}
static u32 timestamp_read(struct card *c, struct reg *r) {
  // 19.2 MHz, as the GT's.
  const u64 ticks = now_ns(c) * 192 / 10000;
  return (r->at & 4) ? (u32)(ticks >> 32) : (u32)ticks;
}
static u32 huc_status_read(struct card *c, struct reg *r) {
  struct uc *u = r->arg;
  return u->huc_good ? BIT(7) : 0;
}
static u32 tlb_cr_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & 1) tlb_forget_ggtt(c);
  return 0;
}

/** One unless somebody has it already (gt.c may: it's the GT's). */
static struct reg *maybe(struct card *c, u32 at, const char *name, u32 value, u32 bits) {
  return reg_find(c, at) == NULL ? reg(c, at, name, value, bits) : NULL;
}

static void registers(struct uc *u) {
  struct card *c = u->c;
  const u32 b = u->base;
  static const char *const scratch[16] = {
      "SOFT_SCRATCH(0)",  "SOFT_SCRATCH(1)",  "SOFT_SCRATCH(2)",  "SOFT_SCRATCH(3)", "SOFT_SCRATCH(4)",  "SOFT_SCRATCH(5)",
      "SOFT_SCRATCH(6)",  "SOFT_SCRATCH(7)",  "SOFT_SCRATCH(8)",  "SOFT_SCRATCH(9)", "SOFT_SCRATCH(10)", "SOFT_SCRATCH(11)",
      "SOFT_SCRATCH(12)", "SOFT_SCRATCH(13)", "SOFT_SCRATCH(14)", "SOFT_SCRATCH(15)"};
  static const char *const flags[2][4] = {{"VF_SW_FLAG(0)", "VF_SW_FLAG(1)", "VF_SW_FLAG(2)", "VF_SW_FLAG(3)"},
                                          {"MED_VF_SW_FLAG(0)", "MED_VF_SW_FLAG(1)", "MED_VF_SW_FLAG(2)", "MED_VF_SW_FLAG(3)"}};
  struct reg *r;
  // (Read only to the driver: these are GuC's own to say.)
  reg(c, b + 0xc000, "GUC_STATUS", 1, 0);
  reg(c, b + 0xc010, "BOOT_HASH_CHK", 0, 0);
  reg(c, b + 0xc014, "GUC_HEADER_INFO", 0, 0);
  // (The names are made up here: huc_found.)
  static const char *const hash[12] = {"HUC_HASH(0)", "HUC_HASH(1)", "HUC_HASH(2)", "HUC_HASH(3)", "HUC_HASH(4)",  "HUC_HASH(5)",
                                       "HUC_HASH(6)", "HUC_HASH(7)", "HUC_HASH(8)", "HUC_HASH(9)", "HUC_HASH(10)", "HUC_HASH(11)"};
  reg(c, b + 0xc0c8, "HUC_HEADER_INFO", 0, 0);
  for (int i = 0; i < 12; i++) reg(c, b + 0xc140 + i * 4, hash[i], 0, 0);
  // Locked as the card's own firmware left them (card-facts: 000d0001 and 00600003). (The media GT's: a guess, the same.)
  r = reg(c, b + 0xc050, "GUC_WOPCM_SIZE", 0x000d0001, ONES);
  r->write = locked_write, r->read = kept_read, r->arg = u;
  r = reg(c, b + 0xc340, "DMA_GUC_WOPCM_OFFSET", 0x00600003, ONES);
  r->write = locked_write, r->read = kept_read, r->arg = u;
  u->wopcm_size = 0x000d0001;
  u->wopcm_offset = 0x00600003;
  reg(c, b + 0xc064, "GUC_SHIM_CONTROL", 0x00008000, ONES);
  for (int i = 0; i < 16; i++) reg(c, b + 0xc180 + i * 4, scratch[i], 0, ONES);
  // (Bit 0 is set here when HuC is authenticated, and kept: see reset().)
  reg(c, b + 0xc1dc, "HUC_KERNEL_LOAD_INFO", 0, 0);
  for (int i = 0; i < 64; i++) {
    static char names[64][24];
    snprintf(names[i], sizeof names[i], "UOS_RSA_SCRATCH(%d)", i);
    reg(c, b + 0xc200 + i * 4, names[i], 0, ONES);
  }
  reg(c, b + 0xc300, "DMA_ADDR_0_LOW", 0, ONES);
  reg(c, b + 0xc304, "DMA_ADDR_0_HIGH", 0, ONES);
  reg(c, b + 0xc308, "DMA_ADDR_1_LOW", 0, ONES);
  reg(c, b + 0xc30c, "DMA_ADDR_1_HIGH", 0, ONES);
  reg(c, b + 0xc310, "DMA_COPY_SIZE", 0, ONES);
  r = reg(c, b + 0xc314, "DMA_CTRL", 0, START_DMA | UOS_MOVE | HUC_UKERNEL);
  r->masked = true, r->write = dma_write, r->arg = u;
  reg(c, b + 0xc398, "GUC_SRAM_STATUS", 0, 0);
  reg(c, b + 0xc3e4, "GUC_MAX_IDLE_COUNT", 0, ONES);
  r = reg(c, b + 0xc3e8, "GUC_PMTIMESTAMP_LO", 0, 0);
  r->read = timestamp_read;
  r = reg(c, b + 0xc3ec, "GUC_PMTIMESTAMP_HI", 0, 0);
  r->read = timestamp_read;
  r = reg(c, b + 0xc4c8, "GUC_SEND_INTERRUPT", 0, 1);
  r->write = host_interrupt_write, r->arg = u;
  reg(c, b + 0xc50c, "GUC_INTR_CHICKEN", 0, ONES);
  reg(c, b + 0xc550, "GUC_BCS_RCS_IER", 0, ONES);
  reg(c, b + 0xc554, "GUC_VCS2_VCS1_IER", 0, ONES);
  reg(c, b + 0xc558, "GUC_WD_VECS_IER", 0, ONES);
  reg(c, b + 0xc55c, "GUC_PM_P24C_IER", 0, ONES);
  if ((r = maybe(c, b + 0xcee8, "GUC_TLB_INV_CR", 0, 1)) != NULL) r->write = tlb_cr_write;
  r = reg(c, b + 0xd3b0, "HUC_STATUS2", 0, 0);
  r->read = huc_status_read, r->arg = u;
  // The GT's, which gt.c may have: as firmware leaves them (card-facts: PMINTRMSK reads 0).
  maybe(c, b + 0xa168, "PMINTRMSK", 0, ONES);
  maybe(c, b + 0xa178, "GUC_ARAT_C6DIS", 0, ONES);
  if (u->gt == 0) maybe(c, 0x13816c, "GT_PM_CONFIG", 0, 1);
  r = reg(c, u->host_interrupt, u->gt == 0 ? "GUC_HOST_INTERRUPT" : "MED_GUC_HOST_INTERRUPT", 0, ONES);
  r->write = host_interrupt_write, r->arg = u;
  for (int i = 0; i < 4; i++) reg(c, u->sw_flag + i * 4, flags[u->gt][i], 0, ONES);
}

// -------------------------------------------------------------------- seams

void guc_new(struct card *c) {
  c->guc = calloc(1, sizeof *c->guc);
  for (int gt = 0; gt < GUCS; gt++) {
    struct uc *u = uc_of(c, gt);
    *u = (struct uc){.c = c, .gt = gt, .base = gt == 0 ? 0 : MEDIA_GT, .host_interrupt = gt == 0 ? 0x1901f0 : 0x190304,
                     .sw_flag = gt == 0 ? 0x190240 : 0x190310, .who = gt == 0 ? "GuC" : "the media GuC",
                     .source = gt == 0 ? FROM_GUC : FROM_MEDIA_GUC, .in_reset = true, .status = 1};
    u->ctx = calloc(CONTEXTS, sizeof *u->ctx);
    registers(u);
    talk_reset(u);
    run_reset(u);
    slpc_reset(u);
    if (c->o.ucode) ucode_new(u);
  }
}

static void reset(struct uc *u, bool with_gt) {
  struct card *c = u->c;
  u->generation++;
  u->running = false;
  u->in_reset = true;
  u->dma_busy = false;
  if (u->ucode != NULL) ucode_reset(u);
  talk_reset(u);
  run_reset(u);
  slpc_reset(u);
  // What a reset leaves: WOPCM's split, which is locked; and HuC, which "survives reset" (xe_huc.c xe_huc_auth). A
  // reset of all of the card (card_reset) makes every register what it was, and so HUC_KERNEL_LOAD_INFO 0: GDRST
  // leaves those that can only be read.
  u->huc_good = peek(c, u->base + 0xc1dc) & 1;
  uc_status(u, 0, 0, 1);
  uc_set(u, 0xc010, 0);
  uc_set(u, 0xc314, 0);
}
void guc_reset(struct card *c, bool with_gt) { reset(uc_of(c, 0), with_gt); }
void guc_reset_media(struct card *c, bool with_gt) { reset(uc_of(c, 1), with_gt); }
