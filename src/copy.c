// The copy engines' commands: copies and fills of plain memory (MEM_COPY,
// MEM_SET, which Linux's xe_migrate.c sends), of pictures (XY_BLOCK_COPY_BLT,
// XY_FAST_COPY_BLT, XY_FAST_COLOR_BLT, which Mesa's blorp does), and
// compression's state from and to memory (XY_CTRL_SURF_COPY_BLT). Nothing is
// ever compressed here: what's written has a state of 0, "as it is", which is
// how a program's memory begins, and a driver finds what it put there itself.
//
// A command that moves much is done a part at a time: engine_state.progress
// is how far it is, in bytes, rows, or pages. Rows are done by copy_fast.c,
// where it can; what's here is for the others, and says what's right.
#include "copy.h"

bool copy_slowly;
u64 copied_fast, copied_slowly;

/** Bytes, about, before it's the main loop's turn. */
enum { A_TURN = 4 * MIB };

// ------------------------------------------------------------- memory

/** Pages that are being read and written, for as long as one part of a command takes. */
static struct copying now;

static enum result lost(struct card *c, struct engine_state *e) {
  return engine_lost(c, e, (struct place){now.reach.fault, false}, now.reach.writing, "its picture or memory");
}
void copy_plain(const struct copying *k, const u8 *at, u64 n) {
  if (at < k->video || (u64)(at - k->video) >= VRAM_CCS) return;
  const u64 from = (u64)(at - k->video) / 512, to = ((u64)(at - k->video) + n + 511) / 512;
  u8 *state = k->video + VRAM_CCS + from;
  for (u64 i = 0; i < to - from; i++)
    if (state[i] != 0) state[i] = 0;
}
static void plain(const u8 *at, u64 n) { copy_plain(&now, at, n); }
static u8 *reached(u64 va, bool write) {
  if (now.lost && now.writing == write && now.page == (va & 0xffffffffffffull) / PAGE) {
    // (Whatever there's to say of that page, copy_fast() has heard.)
    now.reach.faulted = true;
    now.reach.writing = write;
    now.reach.fault = va;
    return NULL;
  }
  return reach_at(&now.reach, va, write);
}
/** n bytes from one address to another; false: some aren't there. */
static bool move(u64 to, u64 from, u64 n) {
  while (n > 0) {
    const u64 a = PAGE - to % PAGE, b = PAGE - from % PAGE, room = a < b ? a : b, part = n < room ? n : room;
    const u8 *s = reached(from, false);
    u8 *t = s != NULL ? reached(to, true) : NULL;
    if (t == NULL) return false;
    memmove(t, s, part);
    plain(t, part);
    to += part;
    from += part;
    n -= part;
  }
  return true;
}
static bool fill(u64 to, u8 byte, u64 n) {
  while (n > 0) {
    const u64 room = PAGE - to % PAGE, part = n < room ? n : room;
    u8 *t = reached(to, true);
    if (t == NULL) return false;
    memset(t, byte, part);
    plain(t, part);
    to += part;
    n -= part;
  }
  return true;
}
static u64 address(u32 low, u32 high) { return ((u64)high << 32 | low) & 0xffffffffffffull; }

/** Rows of memory, from e->progress bytes on: copied, or filled with a byte. */
static enum result lines(struct card *c, struct engine_state *e, u64 to, u32 to_stride, u64 from, u32 from_stride, const u8 *byte, u64 width, u32 height) {
  u8 color[PATTERN];
  if (byte != NULL) memset(color, *byte, sizeof color);
  u64 left = A_TURN;
  for (;;) {
    const u32 y = (u32)(e->progress / width);
    const u64 x = e->progress % width;
    if (y >= height) return DONE;
    const u64 t = to + (u64)y * to_stride, f = from + (u64)y * from_stride;
    // As many rows as there are, or of a long one all that's left, as if each of its pages were a row.
    struct rows w = {.to = {.at = t, .stride = to_stride}, .from = {.at = f, .stride = from_stride}, .width = width, .bytes = 1, .color = byte != NULL ? color : NULL};
    u64 n = height - y, begins = 0;
    if (x != 0 || width > PAGE) {
      // (From where a page is written on: move() has a piece begin there, too, which is the same then if they overlap.)
      begins = -(t + x) % PAGE;
      w.to = (struct place_of){.at = t + x, .stride = PAGE};
      w.from = (struct place_of){.at = f + x, .stride = PAGE};
      w.width = PAGE;
      n = begins != 0 ? 0 : (width - x) / PAGE;
    }
    u64 part = n == 0 ? 0 : copy_fast(&now, &w, 0, n < ONES ? (u32)n : ONES, left) * w.width;
    if (part != 0) copied_fast++;
    else {
      copied_slowly++;
      part = width - x < left ? width - x : left;
      if (begins != 0 && begins < part && !now.slowly && !now.lost && !copy_slowly) part = begins;
      if (byte != NULL ? !fill(t + x, *byte, part) : !move(t + x, f + x, part)) return lost(c, e);
    }
    e->progress += part;
    left -= part < left ? part : left;
    if (left == 0 && !now.lost && e->progress < width * height) return MORE;
  }
}

/** Bits 17 and 19 of both: rows with a stride between them, or sizes in pieces of 256 bytes. */
static enum result mem_copy(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 10) return engine_bad(c, e, "has %u words: it's 10", n);
  const bool rows = w[0] & BIT(17), pages = w[0] & BIT(19);
  const u64 from = address(w[5], w[6]), to = address(w[7], w[8]);
  // (How wide the fields are is a guess, but for the 16 bits that Linux keeps to; a real B580 has the source's stride
  // first.)
  const u64 width = (u64)(FIELD(w[1], 23, 0) + 1) * (pages ? 256 : 1);
  const u32 height = rows ? FIELD(w[2], 17, 0) + 1 : 1, one = FIELD(w[3], 17, 0) + 1, two = FIELD(w[4], 17, 0) + 1;
  if (pages && (from % 256 != 0 || to % 256 != 0))
    return engine_bad(c, e, "is by pieces of 256 bytes, and goes from %llx to %llx, which are no such",
                      (unsigned long long)from, (unsigned long long)to);
  if (rows && height > 1 && width > two)
    engine_say(c, e, WRONG, "writes rows of %llu bytes %u bytes apart: they overlap", (unsigned long long)width, two);
  return lines(c, e, to, two, from, one, NULL, width, height);
}
static enum result mem_set(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 7) return engine_bad(c, e, "has %u words: it's 7", n);
  const bool rows = w[0] & BIT(17);
  const u64 to = address(w[4], w[5]), width = FIELD(w[1], 23, 0) + 1;
  const u32 height = rows ? FIELD(w[2], 17, 0) + 1 : 1, stride = FIELD(w[3], 17, 0) + 1;
  if (rows && height > 1 && width > stride)
    engine_say(c, e, WRONG, "writes rows of %llu bytes %u bytes apart: they overlap", (unsigned long long)width,
               stride);
  const u8 byte = (u8)(w[6] >> 24);
  return lines(c, e, to, stride, 0, 0, &byte, width, height);
}

/** Compression's state of so many pages of memory (8 bytes for each), from or to memory it's plain data in. */
static enum result ctrl_surf(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 5) return engine_bad(c, e, "has %u words: it's 5", n);
  const u32 count = FIELD(w[0], 18, 9) + 1;
  // 1: "direct", the address is where the state's bytes are; 0: it's the memory whose state is meant.
  const bool from_bytes = w[0] & BIT(21), to_bytes = w[0] & BIT(20);
  // (MOCS is in the upper halves' bits 31:28.)
  const u64 from = address(w[1], w[2]), to = address(w[3], w[4]);
  for (; e->progress < count; e->progress++) {
    u64 state = 0;
    const u64 i = e->progress;
    const u8 *s = reached(from_bytes ? from + i * 8 : from + i * PAGE, false);
    u8 *t = s != NULL ? reached(to_bytes ? to + i * 8 : to + i * PAGE, true) : NULL;
    if (t == NULL) return lost(c, e);
    if (from_bytes) {
      if ((from + i * 8) % PAGE > PAGE - 8)
        return engine_bad(c, e, "has its state's bytes at %llx, across pages", (unsigned long long)from);
      memcpy(&state, s, 8);
    } else if (s >= now.video && (u64)(s - now.video) < VRAM_CCS) memcpy(&state, now.video + VRAM_CCS + (u64)(s - now.video) / 512, 8);
    else
      engine_say(c, e, WRONG, "reads the compression's state of %llx, which isn't in video memory: it has none",
                 (unsigned long long)(from + i * PAGE));
    if (to_bytes) {
      if ((to + i * 8) % PAGE > PAGE - 8)
        return engine_bad(c, e, "has its state's bytes at %llx, across pages", (unsigned long long)to);
      memcpy(t, &state, 8);
    } else if (t >= now.video && (u64)(t - now.video) < VRAM_CCS) memcpy(now.video + VRAM_CCS + (u64)(t - now.video) / 512, &state, 8);
    else
      engine_say(c, e, WRONG, "writes the compression's state of %llx, which isn't in video memory: it has none",
                 (unsigned long long)(to + i * PAGE));
  }
  return DONE;
}

// ------------------------------------------------------------ pictures

/** Bytes of an element, by the commands' number of them. */
static const u8 DEPTHS[8] = {1, 2, 4, 8, 12, 16, 0, 0};
/** Pictures of so many bytes an element: what surface.c wants to know of a format. */
static const struct format ELEMENTS[8] = {
    {.bits = 8, .across = 1, .down = 1},  {.bits = 16, .across = 1, .down = 1}, {.bits = 32, .across = 1, .down = 1},
    {.bits = 64, .across = 1, .down = 1}, {.bits = 96, .across = 1, .down = 1}, {.bits = 128, .across = 1, .down = 1},
};
/** How many bytes wide its tiles are (isl_tiling_get_info()). */
static u32 tile_width(const struct surface *s) {
  if (s->tile == TILE_X) return 512;
  if (s->tile == TILE4) return 128;
  if (s->type == TYPE_3D) return s->bytes >= 8 ? 256 : s->bytes == 4 ? 128 : 64;
  return s->bytes >= 8 ? 1024 : s->bytes >= 2 ? 512 : 256;
}
static bool side_right(struct card *c, struct engine_state *e, const struct surface *s) {
  if (s->tile == LINEAR) return true;
  if (s->bytes == 12)
    return engine_bad(c, e, "has a tiled picture of 96 bits an element, and only linear ones may have that"), false;
  const u32 wide = tile_width(s), whole_tile = s->tile == TILE64 ? 64 * KIB : PAGE;
  if (s->pitch % wide != 0)
    engine_say(c, e, WRONG,
               "has a picture %u bytes wide of tiles that are %u bytes wide: rows of tiles have to be whole", s->pitch,
               wide);
  if (s->base % whole_tile != 0)
    engine_say(c, e, WRONG, "has a tiled picture at %llx: one begins where a tile may, every %u bytes",
               (unsigned long long)s->base, whole_tile);
  return true;
}
u64 element_at(const struct side *p, u32 x, u32 y) {
  // One of type 1D may have rows all the same: Linux's fills leave all that's said of the surface at 0, the type too.
  if (p->s.type == TYPE_1D && p->s.tile == LINEAR)
    return surface_at(&p->s, p->x + x, 0, p->layer, p->level, 0, 0) + (u64)(p->y + y) * p->s.pitch;
  return surface_at(&p->s, p->x + x, p->y + y, p->layer, p->level, 0, 0);
}

/** Linear, X, Tile4, Tile64, as blitter commands number them. */
static const u8 TILES[4] = {LINEAR, TILE_X, TILE4, TILE64};
/** Of XY_BLOCK_COPY_BLT and XY_FAST_COLOR_BLT: the word with its pitch, its three of an address and an offset, and its
 * three of a size. */
static bool side_of(struct card *c, struct engine_state *e, struct side *p, u32 depth, u32 pitch, const u32 *where,
                    const u32 *size) {
  memset(p, 0, sizeof *p);
  struct surface *s = &p->s;
  s->type = (enum surface_type)FIELD(size[0], 31, 29);
  if (s->type > TYPE_CUBE)
    return engine_bad(c, e, "has a picture of type %u, and there are 0 to 3", (u32)s->type), false;
  s->tile = (enum tile_mode)TILES[FIELD(pitch, 31, 30)];
  s->format = &ELEMENTS[depth];
  s->base = address(where[0], where[1]);
  s->pitch = (FIELD(pitch, 17, 0) + 1) * (s->tile == LINEAR ? 1 : 4);
  s->width = FIELD(size[0], 27, 14) + 1;
  s->height = FIELD(size[0], 13, 0) + 1;
  s->depth = FIELD(size[1], 31, 21) + 1;
  s->layer = FIELD(size[1], 18, 4) * 4;
  s->tail = FIELD(size[2], 11, 8);
  s->samples = 1;
  const u32 valign = FIELD(size[2], 4, 3);
  surface_lay(s, 16u << FIELD(size[2], 1, 0), valign <= 1 ? 4 : valign == 2 ? 8 : 16);
  p->level = FIELD(size[1], 3, 0);
  p->layer = FIELD(size[2], 31, 21);
  p->x = FIELD(where[2], 13, 0);
  p->y = FIELD(where[2], 29, 16);
  if (p->level == 15) return engine_bad(c, e, "is of a picture's level 15, and there are 0 to 14"), false;
  if (p->layer >= s->depth && p->layer != 0)
    engine_say(c, e, WRONG, "is of a picture's layer %u, and it has %u", p->layer, s->depth);
  return side_right(c, e, s);
}

/** From column x on, how many bytes are next to each other. */
static u32 run(const struct side *p, u32 x) {
  return p->s.tile == LINEAR ? PAGE : 16 - (p->s.at[p->level].x + p->x + x) * p->s.bytes % 16;
}

/** Of `to` the rectangle from x1, y1 to before x2, y2; `from`, from its from_x, from_y on, or a color. */
static enum result picture(struct card *c, struct engine_state *e, const struct side *to, const struct side *from,
                           const u32 *first, const u32 *corners, const u32 *color) {
  const u32 x1 = corners[0] & 0xffff, y1 = corners[0] >> 16, x2 = corners[1] & 0xffff, y2 = corners[1] >> 16,
            bytes = to->s.bytes;
  if (x2 <= x1 || y2 <= y1) {
    engine_say(c, e, NOTE, "is of nothing: from %u,%u to %u,%u", x1, y1, x2, y2);
    return DONE;
  }
  u8 pattern[PATTERN];
  if (color != NULL)
    for (u32 i = 0; i < sizeof pattern; i++) pattern[i] = ((const u8 *)color)[i % bytes];
  const u32 width = x2 - x1, height = y2 - y1;
  struct rows w = {.to = {.side = to, .x = x1, .y = y1}, .width = (u64)width * bytes, .bytes = bytes, .color = color != NULL ? pattern : NULL};
  if (from != NULL) w.from = (struct place_of){.side = from, .x = *first & 0xffff, .y = *first >> 16};
  u64 left = A_TURN;
  while (e->progress < height) {
    const u32 y = (u32)e->progress, fast = copy_fast(&now, &w, y, height - y, left);
    if (fast > 0) {
      copied_fast += fast;
      e->progress += fast;
      if (fast * w.width >= left) return e->progress < height ? MORE : DONE;
      left -= fast * w.width;
      continue;
    }
    copied_slowly++;
    for (u32 x = 0; x < width;) {
      u32 n = least((width - x) * bytes, run(to, x1 + x));
      if (from != NULL) n = least(n, run(from, (*first & 0xffff) + x));
      n = n / bytes * bytes;
      const u64 at = element_at(to, x1 + x, y1 + y);
      if (from != NULL) {
        if (!move(at, element_at(from, (*first & 0xffff) + x, (*first >> 16) + y), n)) return lost(c, e);
      } else {
        for (u32 i = 0; i < n;) {
          u8 *t = reached(at + i, true);
          if (t == NULL) return lost(c, e);
          const u32 room = PAGE - (u32)((at + i) % PAGE), phase = i % bytes,
                    part = least(least(n - i, room), sizeof pattern - phase);
          memcpy(t, pattern + phase, part);
          plain(t, part);
          i += part;
        }
      }
      x += n / bytes;
    }
    e->progress++;
    const u64 cost = w.width * (to->s.tile != LINEAR || (from != NULL && from->s.tile != LINEAR) ? 4 : 1);
    if (cost >= left && !now.lost) return e->progress < height ? MORE : DONE;
    left -= cost < left ? cost : left;
  }
  return DONE;
}

static enum result block_copy(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 22) return engine_bad(c, e, "has %u words: it's 22", n);
  const u32 depth = FIELD(w[0], 21, 19), mode = FIELD(w[0], 13, 12);
  if (DEPTHS[depth] == 0) return engine_bad(c, e, "has %u for its color depth, and there are 0 to 5", depth);
  struct side to, from;
  if (!side_of(c, e, &to, depth, w[1], w + 4, w + 16) || !side_of(c, e, &from, depth, w[8], w + 9, w + 19))
    return FAULTED;
  // 1 and 2 resolve a picture's fast clears in place, and here there are none: all its bytes are there.
  if (mode != 0) {
    engine_say(c, e, NOTE, "resolves a picture (bits 13:12 are %u): nothing is compressed here, so that's done", mode);
    return DONE;
  }
  return picture(c, e, &to, &from, w + 7, w + 2, NULL);
}
static enum result fast_color(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 16) return engine_bad(c, e, "has %u words: it's 16", n);
  const u32 depth = FIELD(w[0], 21, 19);
  if (DEPTHS[depth] == 0) return engine_bad(c, e, "has %u for its color depth, and there are 0 to 5", depth);
  if (FIELD(w[0], 11, 9) != 0)
    engine_say(c, e, UNKNOWN, "fills a picture with several samples: only its first ones are here");
  struct side to;
  if (!side_of(c, e, &to, depth, w[1], w + 4, w + 13)) return FAULTED;
  return picture(c, e, &to, NULL, NULL, w + 2, w + 7);
}
/** The older one, without levels: xe_migrate.c's emit_xy_fast_copy(). */
static enum result fast_copy(struct card *c, struct engine_state *e, const u32 *w, u32 n) {
  if (n != 10) return engine_bad(c, e, "has %u words: it's 10", n);
  // Its numbers for elements are others: 8, 16, 32, 64 and 128 bits are 0, 1, 3, 4 and 5.
  static const u8 depths[8] = {0, 1, 7, 2, 3, 5, 7, 7};
  const u32 depth = depths[FIELD(w[1], 26, 24)];
  if (DEPTHS[depth] == 0) return engine_bad(c, e, "has %u for its color depth", FIELD(w[1], 26, 24));
  struct side to = {.s = {.type = TYPE_2D,
                          .tile = (enum tile_mode)TILES[FIELD(w[0], 14, 13)],
                          .format = &ELEMENTS[depth],
                          .samples = 1,
                          .width = 1,
                          .height = 1,
                          .depth = 1,
                          .tail = 15}};
  struct side from = to;
  from.s.tile = (enum tile_mode)TILES[FIELD(w[0], 21, 20)];
  to.s.base = address(w[4], w[5]);
  from.s.base = address(w[8], w[9]);
  to.s.pitch = (w[1] & 0xffff) * (to.s.tile == LINEAR ? 1 : 4);
  from.s.pitch = (w[7] & 0xffff) * (from.s.tile == LINEAR ? 1 : 4);
  surface_lay(&to.s, 16, 4);
  surface_lay(&from.s, 16, 4);
  if (!side_right(c, e, &to.s) || !side_right(c, e, &from.s)) return FAULTED;
  return picture(c, e, &to, &from, w + 6, w + 2, NULL);
}

enum result copy_command(struct card *c, const struct job *j, const u32 *words, u32 n) {
  struct engine_state *e = state_of(c, j->engine);
  const u32 op = FIELD(words[0], 28, 22);
  if (!e->has_space)
    return engine_bad(c, e, "works on the context's own space, and it has none: its descriptor's bit 8 is off");
  reach_new(&now.reach, c, j);
  now.video = vram(c, 0, PAGE, j->who);
  now.slowly = now.lost = false;
  if (e->id == BCS8 && op != 0x5a && op != 0x5b && op != 0x48)
    engine_say(c, e, UNKNOWN,
               "is on bcs8, a link copy engine: Linux and Mesa only have bcs0 draw pictures, and whether this one can "
               "isn't known");
  switch (op) {
  case 0x41: return block_copy(c, e, words, n);
  case 0x42: return fast_copy(c, e, words, n);
  case 0x44: return fast_color(c, e, words, n);
  case 0x48: return ctrl_surf(c, e, words, n);
  case 0x5a: return mem_copy(c, e, words, n);
  case 0x5b: return mem_set(c, e, words, n);
  default: return engine_bad(c, e, "is no command of a copy engine's");
  }
}
