// What copy.c and copy_fast.c share: the pictures of the copy engine's
// commands, and the fast way to copy and fill them.
#pragma once
#include "engines.h"
#include "render.h"

/** One level and layer of a picture, and what's added to every place in it. */
struct side {
  struct surface s;
  u32 level, layer, x, y;
};
/** Where an element is, by the context's addresses. */
u64 element_at(const struct side *p, u32 x, u32 y);

/** Bytes that a color is repeated to: so many that whole elements of any size fit. */
enum { PATTERN = 48 };
/** What's to be done, in rows and in bytes of a row: each row's bytes are done from the first on, one row after the other. */
struct rows {
  /** Rows of memory: where row 0 is, and how far it's from one to the next. Those of a picture in tiles are at the element x, y of `side`. */
  struct place_of {
    const struct side *side;
    u32 x, y;
    u64 at, stride;
  } to, from;
  /** Bytes of a row. */
  u64 width;
  /** Of an element. */
  u32 bytes;
  /** What it's filled with, PATTERN bytes; NULL: it's a copy. */
  const u8 *color;
};
/** Memory as it's reached while a part of a command is done; and where video memory begins, for compression's state. */
struct copying {
  struct reach reach;
  u8 *video;
  /** This part is nothing for the fast way: what's read is written, too, or a page is there twice. */
  bool slowly;
  /** An address that the fast way found nothing at: the slow way has to come to it by itself, and only that is a fault. */
  bool lost, writing;
  u64 page;
};
/**
 * Does as many rows from `first` on as it likes, about `most` bytes, and gives how many: 0: they're for the slow way, which does one after
 * the other. What's in memory in the end, and what's said, is the same.
 */
u32 copy_fast(struct copying *k, const struct rows *w, u32 first, u32 rows, u64 most);
/** Compression's state of video memory, half a byte for 256 bytes: what's just been written isn't compressed. */
void copy_plain(const struct copying *k, const u8 *at, u64 n);
/** Only tests set it: all is done a piece after the other. */
extern bool copy_slowly;
/** Rows done by either, for those. */
extern u64 copied_fast, copied_slowly;
