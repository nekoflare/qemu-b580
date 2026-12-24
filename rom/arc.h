// The card's display, as the option ROM's driver sees it: what's lit, the
// monitor's EDID, and another mode. It knows nothing of UEFI (driver.c does):
// the card is reached by three functions, so that the tests run it, too.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/** Pixels across, and lines down: where the sync begins and ends, and all with the blanking. */
struct timing {
  u32 khz;
  u16 width, hsync_from, hsync_to, htotal;
  u16 height, vsync_from, vsync_to, vtotal;
  bool h_positive, v_positive;
};

struct arc {
  /** Of BAR 0: registers of 32 bits. */
  u32 (*read)(void *of, u32 at);
  void (*write)(void *of, u32 at, u32 v);
  /** Microseconds go by. */
  void (*wait)(void *of, u32 us);
  void *of;

  // From here on it's arc_look()'s.
  /** The lit pipe, 0 to 3; its port, 0 to 3 for TC1 to TC4, or -1: another. */
  int pipe, port;
  /** It speaks TMDS (HDMI or DVI), whose modes can be set here; DisplayPort's link would have to be trained. */
  bool tmds;
  /** The port's lanes are the other way round. */
  bool reversed;
  /** The lit mode, which is the monitor's best: whoever lit it saw to that. */
  struct timing first;
  /** What's lit now. */
  struct timing now;
  /** Its picture: in the GGTT, in video memory (BAR 2), and how many bytes a line has. */
  u32 surface;
  u64 vram;
  u32 stride;
};

/** The modes there are besides the lit one: which of them a monitor takes, arc_offers() says. */
extern const struct timing ARC_MODES[];
extern const u32 ARC_MODE_COUNT;

/** Finds out what's lit. NULL, or why there's nothing to be shown: then a isn't to be used. */
const char *arc_look(struct arc *a);
/** A block of 128 bytes of the monitor's EDID (0 or 1); false if nobody answers, or it doesn't add up. */
bool arc_edid(struct arc *a, u32 block, u8 *to);
/** Whether the monitor whose EDID that is (n blocks of 128 bytes; 0: unknown) says that it shows t, and arc_set() can. */
bool arc_offers(const struct arc *a, const struct timing *t, const u8 *edid, u32 n);
/** Lights that mode, with a linear picture of 32 bits a pixel where the first one was. NULL, or what went wrong. */
const char *arc_set(struct arc *a, const struct timing *t);
