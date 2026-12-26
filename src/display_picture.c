// What the monitor shows, worked out when somebody wants to see it: from the
// planes and the pointer as they're live, the GGTT, and what's in video
// memory. A page that isn't there is black.
//
// Who shows it all the time (window.c) wants to know what has changed.
// Nobody tells: the guest's CPUs write to video memory without the card. So
// each page of what's shown is looked at once a frame, all its bytes, by a sum of
// them (page_sum()); rows are only made anew if one of theirs has another
// sum, or if a register that has to do with them isn't as it was.
//
// Pages are found first, by the main thread, as something may have to be
// said of them; rows are computed after that, by a crew if they're many.
#include "crew.h"
#include "display.h"
#include "host.h"
#include <stdlib.h>
#include <string.h>

/** Pages of a surface that are found at once, at the most; rows of a piece of work; pixels from which on others help with them. */
enum { PAGES = 65536, PIECE = 60, MANY = 400000 };
enum { WIDEST = 8192 };

static inline u32 least_u32(u32 a, u32 b) { return a < b ? a : b; }

// ----------------------------------------------------------------- memory

struct surface {
  struct card *c;
  u32 at, stride, tiling;
  /** Its pages are those of a table in the GGTT, from there on, and `at` is 0: it counts from the picture's beginning. */
  bool by_table;
  u32 table;
  /** Its pages, from that one of the GGTT's on; and where a list of them is. */
  u32 first, n;
  const u8 *const *pages;
  /** The page that was looked at last, of those that aren't in there. */
  u32 page;
  const u8 *bytes;
};
/** A page of the GGTT's, or NULL. (What's wrong has been said when the plane went on.) */
static const u8 *leads(const struct surface *s, u32 at, u64 e) {
  return (e & 3) == 3 && (e & 0xffffffffff000ull) < VRAM ? entry_shown(s->c, at, e, "the display") : NULL;
}
static const u8 *shown(const struct surface *s, u32 at) {
  u64 e = 0;
  if (!s->by_table) e = ggtt_peek(s->c, at / PAGE);
  else if (!ggtt_look(s->c, s->table + at / PAGE * 8, &e, 8)) return NULL;
  return leads(s, at, e);
}
static struct surface surface_of(struct card *c, const struct layer *l, int layer) {
  const bool by_table = layer_by_table(l, layer);
  const u32 at = layer_surface(l, layer);
  return (struct surface){.c = c, .at = by_table ? 0 : at, .by_table = by_table, .table = at, .stride = layer_stride(l, layer), .tiling = FIELD(l->live[CTL], 12, 10)};
}
static inline const u8 *page_at(struct surface *s, u32 at) {
  const u32 page = at / PAGE;
  if (page - s->first < s->n) return s->pages[page - s->first];
  if (page != s->page || s->bytes == NULL) {
    s->page = page;
    s->bytes = shown(s, at);
  }
  return s->bytes;
}
static inline void copy(struct surface *s, u8 *to, u32 at, u32 n) {
  const u8 *from = page_at(s, at);
  if (from != NULL) memcpy(to, from + at % PAGE, n);
  else memset(to, 0, n);
}
/** n bytes of row y, from byte x on. */
static inline void fetch(struct surface *s, u32 x, u32 y, u8 *to, u32 n) {
  while (n > 0) {
    u32 at, part;
    if (s->tiling == 1) {
      // X: 512 bytes by 8 rows, one after the other.
      at = y / 8 * s->stride * 8 + x / 512 * PAGE + y % 8 * 512 + x % 512;
      part = 512 - x % 512;
    } else if (s->tiling == 5) {
      // Tile4: 128 bytes by 32 rows, of pieces of 16 bytes by 4 rows; four in a row, two rows of them, and so on (Mesa's isl_tiled_memcpy.c draws it).
      if (x % 128 == 0 && n >= 128) {
        // All of a tile's row at once: most pictures come this way.
        const u8 *tile = page_at(s, s->at + y / 32 * s->stride * 32 + x / 128 * PAGE);
        const u32 row = ((y / 4 & 1) << 2 | (y / 4 & 6) << 3) * 64 + y % 4 * 16;
        if (tile == NULL) memset(to, 0, 128);
        else
          for (u32 k = 0; k < 8; k++) memcpy(to + k * 16, tile + row + ((k & 3) | (k & 4) << 1) * 64, 16);
        to += 128;
        x += 128;
        n -= 128;
        continue;
      }
      const u32 cx = x / 16 % 8, cy = y / 4 % 8;
      const u32 piece = (cx & 3) | (cy & 1) << 2 | (cx & 4) << 1 | (cy & 6) << 3;
      at = y / 32 * s->stride * 32 + x / 128 * PAGE + piece * 64 + y % 4 * 16 + x % 16;
      part = 16 - x % 16;
    } else {
      at = y * s->stride + x;
      part = PAGE - (s->at + at) % PAGE;
    }
    if (part > n) part = n;
    copy(s, to, s->at + at, part);
    to += part;
    x += part;
    n -= part;
  }
}

/** Bytes of a tile's row, and rows. */
static u32 tile_width(u32 tiling) { return tiling == 1 ? 512 : 128; }
static u32 tile_height(u32 tiling) { return tiling == 1 ? 8 : 32; }

/** All pages of a surface that somebody looks at; and what they had in them when it was last looked. */
struct pages {
  const u8 **at;
  u64 *sums;
  u32 room;
  /** Of what surface the sums are: how many. */
  u32 summed;
};
/** Finds those that have its rows from `row` to before `end`, up to byte `width` of each. Too many: none. */
static void find_pages(struct surface *s, struct pages *p, u32 row, u32 end, u32 width) {
  u64 from, to;
  if (s->tiling == 1 || s->tiling == 5) {
    const u64 high = tile_height(s->tiling), wide = tile_width(s->tiling);
    from = row / high * s->stride * high;
    to = (end - 1) / high * s->stride * high + (width + wide - 1) / wide * PAGE;
  } else {
    from = (u64)row * s->stride;
    to = (u64)(end - 1) * s->stride + width;
  }
  s->n = 0;
  from = (s->at + from) / PAGE;
  to = (s->at + to + PAGE - 1) / PAGE;
  if (to > 4 * GIB / PAGE || to - from > PAGES) return;
  const u32 n = (u32)(to - from);
  if (n > p->room) {
    free(p->at);
    free(p->sums);
    p->at = malloc(n * sizeof *p->at);
    p->sums = malloc(n * sizeof *p->sums);
    if (p->at == NULL || p->sums == NULL) bug("no memory for a picture's pages");
    p->room = n;
    p->summed = 0;
  }
  // (A list of them that's in video memory is read a page at a time.)
  u64 list[512];
  for (u32 i = 0; i < n; i++) {
    const u32 page = (u32)from + i;
    if (!s->by_table) p->at[i] = shown(s, page * PAGE);
    else {
      if ((i == 0 || page % 512 == 0) && !ggtt_look(s->c, s->table + page / 512 * PAGE, list, PAGE)) memset(list, 0, sizeof list);
      p->at[i] = leads(s, page * PAGE, list[page % 512]);
    }
  }
  s->first = (u32)from;
  s->n = n;
  s->pages = p->at;
}

// ----------------------------------------------------- whether it has changed

typedef u64 v4 __attribute__((vector_size(32)));
/** What each 32 bytes of a KiB are mixed with, so that it matters where they are. */
static v4 mixed[32];
static void mix(void) {
  if (mixed[0][0] != 0) return;
  u64 v = 0x9e3779b97f4a7c15ull;
  for (u32 i = 0; i < 32 * 4; i++) {
    // (splitmix64.)
    v += 0x9e3779b97f4a7c15ull;
    u64 x = (v ^ v >> 30) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ x >> 27) * 0x94d049bb133111ebull;
    mixed[i / 4][i % 4] = x ^ x >> 31;
  }
}
/**
 * 64 bits that all of a page's bytes go into, as XXH3 does it: halves of 64 bits multiplied, and added up with the bits themselves. That
 * two pages have the same one happens once in some 10^19, which isn't soon at 60 pictures a second.
 */
__attribute__((always_inline)) static inline u64 page_sum(const u8 *page) {
  v4 all[4] = {mixed[0], mixed[9], mixed[18], mixed[27]};
  for (u32 at = 0; at < PAGE; at += KIB) {
    for (u32 i = 0; i < 32; i += 4)
      for (u32 k = 0; k < 4; k++) {
        v4 d;
        memcpy(&d, page + at + (i + k) * 32, 32);
        const v4 x = d ^ mixed[i + k];
        all[k] += (x & 0xffffffff) * (x >> 32) + __builtin_shufflevector(d, d, 1, 0, 3, 2);
      }
    for (u32 k = 0; k < 4; k++) all[k] = (all[k] ^ all[k] >> 47 ^ mixed[k * 5 + at / KIB]) * 0x9e3779b1;
  }
  u64 sum = PAGE;
  for (u32 k = 0; k < 4; k++)
    for (u32 i = 0; i < 4; i++) sum = (sum ^ all[k][i] ^ all[k][i] >> 29) * 0x9fb21c651e98df25ull, sum ^= sum >> 32;
  return sum;
}
/** Sums up all pages; `changed` has a byte for each that isn't as it was, and it's said whether any is. */
__attribute__((always_inline)) static inline bool sum_up(const struct surface *s, struct pages *p, u8 *changed) {
  const bool same = p->summed == s->n;
  bool any = false;
  for (u32 i = 0; i < s->n; i++) {
    const u64 sum = p->at[i] != NULL ? page_sum(p->at[i]) : 1;
    changed[i] = !same || sum != p->sums[i];
    any |= changed[i];
    p->sums[i] = sum;
  }
  p->summed = s->n;
  return any;
}

// ----------------------------------------------------------------- pixels

static u32 argb(u32 a, u32 r, u32 g, u32 b) { return a << 24 | r << 16 | g << 8 | b; }
static inline u32 clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u32)v; }
/** Half a float, 0 to 1, as 0 to 255. */
static inline u32 half8(u16 h) {
  const u32 e = (h >> 10) & 31, m = h & 1023, shift = 25 - (e < 15 ? e : 15);
  const u32 v = ((1024 + m) * 255 + (1u << (shift - 1))) >> shift;
  return h >> 15 || e == 0 ? 0 : e >= 15 ? 255 : v;
}
/** How Y'CbCr of 8 bits is made RGB, as BT.601 or 709 has it, all of its range or only TV's. */
struct yuv {
  int black, scale, rv, gu, gv, bu;
};
static struct yuv yuv_of(bool wide, bool full) {
  const int k = full ? 224 : 255;
  // (Coefficients for TV's range; for the full one they're 224/255 of these.)
  return (struct yuv){.black = full ? 0 : 16, .scale = full ? 1 << 16 : 76309,
                      .rv = (wide ? 117504 : 104597) * k / 255, .gu = (wide ? 13954 : 25675) * k / 255,
                      .gv = (wide ? 34903 : 53279) * k / 255, .bu = (wide ? 138453 : 132201) * k / 255};
}
static inline u32 yuv(const struct yuv *f, int y, int u, int v) {
  const int l = (y - f->black) * f->scale;
  u -= 128;
  v -= 128;
  return argb(255, clamp8((l + f->rv * v + 32768) >> 16), clamp8((l - f->gu * u - f->gv * v + 32768) >> 16), clamp8((l + f->bu * u + 32768) >> 16));
}

struct row {
  u32 format, color;
  bool swapped;
  struct yuv yuv;
};
/** A row's bytes as ARGB; chroma: the row of the plane that has it, if that's another. */
__attribute__((always_inline)) static inline void convert(const struct row *f, const u8 *restrict from, const u8 *restrict chroma, u32 *restrict to, u32 n) {
  const u16 *half = (const u16 *)(const void *)from;
  const u32 *word = (const u32 *)(const void *)from;
  const struct yuv c = f->yuv;
  // (Loops are kept such that the compiler does eight at once.)
  u8 y[WIDEST + 1], u[WIDEST + 1], v[WIDEST + 1];
  switch (f->format) {
  case 8:
    if (!f->swapped) return (void)memcpy(to, from, (size_t)n * 4);
    for (u32 i = 0; i < n; i++) to[i] = (word[i] & 0xff00ff00) | FIELD(word[i], 7, 0) << 16 | FIELD(word[i], 23, 16);
    return;
  case 4:
    if (f->swapped)
      for (u32 i = 0; i < n; i++) to[i] = argb((word[i] >> 30) * 85, word[i] >> 2 & 255, word[i] >> 12 & 255, word[i] >> 22 & 255);
    else
      for (u32 i = 0; i < n; i++) to[i] = argb((word[i] >> 30) * 85, word[i] >> 22 & 255, word[i] >> 12 & 255, word[i] >> 2 & 255);
    return;
  case 12: {
    u8 eight[WIDEST * 4];
    for (u32 i = 0; i < n * 4; i++) eight[i] = (u8)half8(half[i]);
    if (f->swapped)
      for (u32 i = 0; i < n; i++) to[i] = argb(eight[i * 4 + 3], eight[i * 4], eight[i * 4 + 1], eight[i * 4 + 2]);
    else
      for (u32 i = 0; i < n; i++) to[i] = argb(eight[i * 4 + 3], eight[i * 4 + 2], eight[i * 4 + 1], eight[i * 4]);
    return;
  }
  case 28:
    for (u32 i = 0; i < n; i++) {
      const u32 w = half[i], r = w >> 11, g = (w >> 5) & 63, b = w & 31;
      to[i] = argb(255, r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2);
    }
    return;
  case 24:
    for (u32 i = 0; i < n; i++) to[i] = argb(255, from[i], from[i], from[i]);
    return;
  case 0: {
    // YUYV, UYVY, YVYU, VYUY: where Y, U and V are in four bytes.
    static const u8 order[4][3] = {{0, 1, 3}, {1, 0, 2}, {0, 3, 1}, {1, 2, 0}};
    const u32 yo = order[f->color & 3][0] * 8, uo = order[f->color & 3][1] * 8, vo = order[f->color & 3][2] * 8;
    for (u32 i = 0; i < (n + 1) / 2; i++) {
      const u32 w = word[i];
      y[i * 2] = (u8)(w >> yo), y[i * 2 + 1] = (u8)(w >> (yo + 16));
      u[i * 2] = u[i * 2 + 1] = (u8)(w >> uo);
      v[i * 2] = v[i * 2 + 1] = (u8)(w >> vo);
    }
    for (u32 i = 0; i < n; i++) to[i] = yuv(&c, y[i], u[i], v[i]);
    return;
  }
  case 16:
    for (u32 i = 0; i < n; i++) to[i] = yuv(&c, word[i] >> 16 & 255, word[i] >> 8 & 255, word[i] & 255) & (0xffffff | (word[i] & 0xff000000));
    return;
  case 2: case 6: case 10: case 14: {
    // (Of more than 8 bits the upper ones.)
    const bool more = f->format != 2;
    if (more) for (u32 i = 0; i < n; i++) y[i] = from[i * 2 + 1];
    if (chroma == NULL) memset(u, 128, n), memset(v, 128, n);
    else if (more) for (u32 i = 0; i < (n + 1) / 2; i++) u[i * 2] = u[i * 2 + 1] = chroma[i * 4 + 1], v[i * 2] = v[i * 2 + 1] = chroma[i * 4 + 3];
    else for (u32 i = 0; i < (n + 1) / 2; i++) u[i * 2] = u[i * 2 + 1] = chroma[i * 2], v[i * 2] = v[i * 2 + 1] = chroma[i * 2 + 1];
    if (!more) memcpy(y, from, n);
    for (u32 i = 0; i < n; i++) to[i] = yuv(&c, y[i], u[i], v[i]);
    return;
  }
  default:
    // Something that isn't told apart here yet: grey, so that it's seen that there's a plane.
    for (u32 i = 0; i < n; i++) to[i] = 0xff808080;
  }
}

// ------------------------------------------------------------ one over another

enum alpha { OPAQUE = 0, PREMULTIPLIED = 2, STRAIGHT = 3 };
/** x / 255, for up to 65534. */
static inline u32 by255(u32 x) { return (x + 1 + (x >> 8)) >> 8; }
/** The upper byte of what's made is nothing. */
__attribute__((always_inline)) static inline void blend(u32 *restrict under, const u32 *restrict over, u32 n, enum alpha kind, u32 all) {
  if (kind == OPAQUE && all == 255) return (void)memcpy(under, over, (size_t)n * 4);
  if (kind == PREMULTIPLIED && all == 255) {
    // The usual one, two colors at a time: v + (u * rest + 127) / 255, and no more than 255.
    for (u32 i = 0; i < n; i++) {
      const u32 v = over[i], u = under[i], rest = 255 - (v >> 24);
      const u32 rb = (u & 0xff00ff) * rest + 0x7f007f, g = (u >> 8 & 0xff) * rest + 0x7f;
      u32 two = (v & 0xff00ff) + ((rb + 0x10001 + (rb >> 8 & 0xff00ff)) >> 8 & 0xff00ff), one = (v >> 8 & 0xff) + by255(g);
      two |= (two >> 8 & 0x10001) * 255;
      one |= (one >> 8) * 255;
      under[i] = (two & 0xff00ff) | (one & 0xff) << 8;
    }
    return;
  }
  for (u32 i = 0; i < n; i++) {
    const u32 v = over[i], u = under[i];
    const u32 a = by255((kind == OPAQUE ? 255 : v >> 24) * all);
    const u32 mine = kind == STRAIGHT ? a : all, rest = 255 - a;
    u32 out = 0;
    for (u32 s = 0; s < 24; s += 8) {
      const u32 x = ((v >> s) & 255) * mine + ((u >> s) & 255) * rest + 127;
      out |= by255(x < 65025 ? x : 65025) << s;
    }
    under[i] = out;
  }
}

struct canvas {
  u32 *pixels;
  u32 width, height;
};
/** Where a scaler puts what's bound to it (0: the pipe, else the plane, counted from 1 as layers are): false if none is. */
static bool scaler(struct card *c, const struct pipe *p, u32 binding, u32 *x, u32 *y, u32 *w, u32 *h) {
  for (u32 s = 0; s < 2; s++) {
    const u32 at = 0x68100 + (u32)p->i * 0x800 + s * 0x100;
    const u32 ctl = peek(c, at + 0x80);
    if (!(ctl >> 31) || FIELD(ctl, 27, 25) != binding) continue;
    const u32 pos = peek(c, at + 0x70), size = peek(c, at + 0x74);
    *x = pos >> 16;
    *y = pos & 0xffff;
    *w = size >> 16;
    *h = size & 0xffff;
    return *w > 0 && *h > 0;
  }
  return false;
}

/** A plane or a pointer, as its rows are drawn. */
struct drawing {
  struct surface s, luma;
  struct row f;
  /** What of memory it is: bytes of a pixel, columns and rows, from where on; of a picture in two planes the rows of luma. */
  u32 cpp, width, height, ox, oy, luma_y;
  /** Where it goes, and how much of each row is seen. */
  u32 x, y, w, h, shown;
  bool scaled, upside, mirrored, planar, plain;
  enum alpha kind;
  u32 all;
  /** Which column each of the screen's is. */
  const u32 *column;
};
/** What's to be known of a layer; false: nothing is seen of it. */
static bool plane_drawing(struct card *c, struct pipe *p, int layer, const struct canvas *to, struct drawing *d) {
  static u32 columns[LAYERS][WIDEST];
  const struct layer *l = &p->layer[layer];
  const u32 ctl = l->live[CTL];
  memset(d, 0, sizeof *d);
  d->cpp = format_bytes(ctl);
  d->s = surface_of(c, l, layer);
  if (d->cpp == 0 || d->s.stride == 0) return false;
  // The rows with luma of a picture in two planes are another plane's, of this pipe (4 or 5: PLANE_CUS_CTL bit 30).
  const u32 cus = l->live[CUS_CTL], format = FIELD(ctl, 27, 23);
  const struct layer *luma = &p->layer[FIELD(cus, 30, 30) ? 5 : 4];
  d->planar = (format == 2 || format == 6 || format == 10 || format == 14) && cus >> 31 && luma->on;
  if ((ctl & 1 << 19) != 0) return false;
  d->luma = (struct surface){.c = c};
  if (d->planar) d->luma = surface_of(c, luma, 1);
  d->luma_y = luma->live[OFFSET] >> 16;

  const u32 size = d->planar ? luma->live[SIZE] : l->live[SIZE];
  d->width = least_u32((size & 0xffff) + 1, WIDEST);
  d->height = (size >> 16) + 1;
  d->ox = l->live[OFFSET] & 0xffff, d->oy = l->live[OFFSET] >> 16;
  d->x = l->live[POS] & 0xffff, d->y = l->live[POS] >> 16, d->w = d->width, d->h = d->height;
  d->scaled = scaler(c, p, (u32)layer, &d->x, &d->y, &d->w, &d->h);
  if (d->x >= to->width) return false;
  d->shown = least_u32(d->w, to->width - d->x);

  const u32 color = l->live[COLOR_CTL];
  d->f = (struct row){.format = format, .swapped = ctl >> 20 & 1, .color = FIELD(ctl, 17, 16), .yuv = yuv_of(FIELD(color, 19, 17) != 1, color >> 28 & 1)};
  // PLANE_KEYMSK's bit 31: all of it is as clear as PLANE_KEYMAX's upper byte says.
  d->all = l->live[KEYMSK] >> 31 ? l->live[KEYMAX] >> 24 : 255;
  d->kind = FIELD(color, 5, 4) == 1 ? OPAQUE : FIELD(color, 5, 4);
  const u32 turned = FIELD(ctl, 1, 0);
  d->upside = turned == 2;
  d->mirrored = ((ctl >> 8) & 1) != (turned == 2);
  // What needs nothing done to it goes straight to where it's shown.
  d->plain = format == 8 && !d->f.swapped && d->kind == OPAQUE && d->all == 255 && !d->scaled && !d->mirrored;
  if (d->scaled || d->mirrored) {
    u32 *column = columns[layer];
    for (u32 i = 0; i < d->shown; i++) {
      const u32 k = d->scaled ? (u32)((u64)i * d->width / d->w) : i;
      column[i] = d->mirrored ? d->width - 1 - k : k;
    }
    d->column = column;
  }
  return true;
}
/** Its rows of memory, from the first to after the last. */
static void plane_pages(struct drawing *d, struct pages *pages) {
  find_pages(&d->s, &pages[0], d->oy, d->oy + (d->planar ? (d->height + 1) / 2 : d->height), d->planar ? (d->ox * 2 + (d->width + 1) / 2 * 2) * d->cpp : (d->ox + d->width) * d->cpp);
  if (d->planar) find_pages(&d->luma, &pages[1], d->luma_y, d->luma_y + d->height, d->width * d->cpp);
}
/** Nothing is seen behind it: what's there needn't be drawn. */
static bool covers(const struct drawing *d, const struct canvas *of) {
  return d->x == 0 && d->y == 0 && d->shown == of->width && d->h >= of->height && d->kind == OPAQUE && d->all == 255;
}
/** The pointer, as a plane that's under nothing. */
static bool pointer_drawing(struct card *c, struct pipe *p, const struct canvas *to, struct drawing *d) {
  const struct layer *l = &p->layer[0];
  const u32 size = pointer_size(l->live[CTL]);
  if (size == 0) return false;
  *d = (struct drawing){.s = {.c = c, .at = layer_surface(l, 0), .stride = size * 4}, .cpp = 4, .width = size, .kind = PREMULTIPLIED, .all = 255};
  d->height = least_u32(l->live[CUR_FBC] >> 31 ? (l->live[CUR_FBC] & 0xff) + 1 : size, size);
  d->upside = l->live[CTL] >> 15 & 1;
  return true;
}

/** Of the screen's rows [from, end) those that it has. */
__attribute__((always_inline)) static inline void plane_rows(const struct drawing *d, const struct canvas *to, u32 from, u32 end) {
  // (Up to 16 bytes more are read of a row of pixels in twos and fours.)
  static _Thread_local u8 bytes[WIDEST * 8 + 16], chroma[WIDEST * 4 + 16];
  static _Thread_local u32 line[WIDEST], wide[WIDEST];
  struct surface s = d->s, luma = d->luma;
  u32 last = ONES;
  for (u32 at = from > d->y ? from : d->y; at < end && at - d->y < d->h; at++) {
    const u32 row = at - d->y;
    u32 k = d->scaled ? (u32)((u64)row * d->height / d->h) : row;
    if (d->upside) k = d->height - 1 - k;
    u32 *out = to->pixels + (size_t)at * to->width + d->x;
    if (d->plain) {
      fetch(&s, d->ox * 4, d->oy + k, (u8 *)out, d->shown * 4);
      continue;
    }
    if (k != last) {
      if (d->planar) {
        fetch(&luma, 0, d->luma_y + k, bytes, d->width * d->cpp);
        fetch(&s, d->ox * d->cpp * 2, d->oy + k / 2, chroma, (d->width + 1) / 2 * 2 * d->cpp);
      } else
        // (YUYV has two pixels' colors together.)
        fetch(&s, d->ox * d->cpp, d->oy + k, bytes, (d->f.format == 0 ? (d->width + 1) & ~1u : d->width) * d->cpp);
      convert(&d->f, bytes, d->planar ? chroma : NULL, line, d->width);
      last = k;
    }
    if (d->column != NULL)
      for (u32 i = 0; i < d->shown; i++) wide[i] = line[d->column[i]];
    blend(out, d->column != NULL ? wide : line, d->shown, d->kind, d->all);
  }
}
/** The pointer's place: a sign and how far, each. */
static void pointer_place(u32 pos, int *x, int *y) {
  *x = pos & 0x8000 ? -(int)(pos & 0x7fff) : (int)(pos & 0x7fff);
  *y = pos >> 31 ? -(int)FIELD(pos, 30, 16) : (int)FIELD(pos, 30, 16);
}
__attribute__((always_inline)) static inline void pointer_rows(const struct drawing *d, int x, int y, const struct canvas *to, u32 from, u32 end) {
  struct surface s = d->s;
  u32 line[256];
  const int skip = x < 0 ? -x : 0;
  if (skip >= (int)d->width || x + skip >= (int)to->width) return;
  const u32 n = least_u32(d->width - (u32)skip, to->width - (u32)(x + skip));
  for (u32 row = 0; row < d->height; row++) {
    const int at = y + (int)row;
    if (at < (int)from || at >= (int)end) continue;
    fetch(&s, 0, d->upside ? d->width - 1 - row : row, (u8 *)line, d->width * 4);
    blend(to->pixels + (size_t)at * to->width + (u32)(x + skip), line + skip, n, PREMULTIPLIED, 255);
  }
}

// ---------------------------------------------------------- all of a picture

/** All that a picture is made of, and rows of it that are to be made. */
struct making {
  struct canvas to;
  bool covered;
  u32 behind;
  struct drawing layer[LAYERS];
  /** Those that are seen: bits. */
  u32 seen;
  int x, y;
  struct colors colors;
  /** Pieces of work: from which row to which. */
  struct {
    u16 from, end;
  } piece[WIDEST];
  u32 pieces;
};
/** What was there the last time somebody looked. */
struct looked {
  /** Whether what's in the picture is of all this. */
  bool good;
  /** Registers, but the pointer's; and colors. */
  u32 words[16 + LAYERS * 12];
  /** The same, and the pointer's, as they were when the pages were asked for that the host's card brings. */
  u32 asked[16 + LAYERS * 12];
  struct colors colors;
  /** The pointer's: whether it's there, its size, its place, how it's turned; and the rows it was in. */
  u32 pointer[4];
  int from, end;
  struct pages pages[LAYERS][2];
};

__attribute__((always_inline)) static inline void make_piece(void *arg, u32 i) {
  const struct making *m = arg;
  const u32 from = m->piece[i].from, end = m->piece[i].end;
  if (!m->covered)
    for (size_t k = (size_t)from * m->to.width; k < (size_t)end * m->to.width; k++) m->to.pixels[k] = m->behind;
  for (u32 l = 1; l < LAYERS; l++)
    if (m->seen & BIT(l)) plane_rows(&m->layer[l], &m->to, from, end);
  if (m->seen & 1) pointer_rows(&m->layer[0], m->x, m->y, &m->to, from, end);
  color_out(&m->colors, m->to.pixels + (size_t)from * m->to.width, (size_t)(end - from) * m->to.width);
}
static void piece_any(void *arg, u32 i) { make_piece(arg, i); }
static bool sums_any(const struct surface *s, struct pages *p, u8 *changed) { return sum_up(s, p, changed); }
#ifdef __x86_64__
__attribute__((target("avx2"))) static void piece_v3(void *arg, u32 i) { make_piece(arg, i); }
__attribute__((target("avx2"))) static bool sums_v3(const struct surface *s, struct pages *p, u8 *changed) { return sum_up(s, p, changed); }
#endif
static bool newer(void) {
#ifdef __x86_64__
  return __builtin_cpu_supports("avx2");
#else
  return false;
#endif
}
static bool sums(const struct surface *s, struct pages *p, u8 *changed) {
#ifdef __x86_64__
  if (newer()) return sums_v3(s, p, changed);
#endif
  return sums_any(s, p, changed);
}

static void mark(u8 *rows, u32 height, i64 from, i64 end) {
  for (i64 i = from < 0 ? 0 : from; i < end && i < height; i++) rows[i] = 1;
}
/** Registers, but the pointer's, that a picture is made by. */
static void words_of(struct card *c, const struct pipe *p, const struct making *m, u32 *words) {
  const u32 first[6] = {(u32)p->i, m->to.width, m->to.height, p->t.width, p->t.height, m->behind};
  memcpy(words, first, sizeof first);
  u32 n = 6;
  for (u32 s = 0; s < 2; s++)
    for (u32 k = 0; k < 3; k++) words[n++] = peek(c, 0x68100 + (u32)p->i * 0x800 + s * 0x100 + (u32[]){0x80, 0x70, 0x74}[k]);
  for (int i = 1; i < LAYERS; i++) {
    const struct layer *l = &p->layer[i];
    static const u8 those[] = {CTL, STRIDE, POS, SIZE, KEYMSK, KEYMAX, OFFSET, CUS_CTL, COLOR_CTL};
    words[n++] = l->on;
    for (u32 k = 0; k < COUNT(those); k++) words[n++] = l->live[those[k]];
  }
}
/** Which of the screen's rows aren't as they were when somebody last looked. */
static void what_changed(struct card *c, struct looked *was, const struct pipe *p, const struct making *m, u8 *rows) {
  static u8 changed[PAGES];
  u32 words[COUNT(was->words)] = {0};
  words_of(c, p, m, words);
  const u32 height = m->to.height;
  if (!was->good || memcmp(words, was->words, sizeof words) != 0 || memcmp(&m->colors, &was->colors, sizeof m->colors) != 0) mark(rows, height, 0, height);
  memcpy(was->words, words, sizeof words);
  was->colors = m->colors;
  was->good = true;

  // The pointer's old place, and its new one.
  const struct layer *l = &p->layer[0];
  const u32 pointer[4] = {m->seen & 1, l->live[CTL], l->live[CURPOS], l->live[CUR_FBC]};
  bool other = memcmp(pointer, was->pointer, sizeof pointer) != 0;
  if (m->seen & 1) other |= sums(&m->layer[0].s, &was->pages[0][0], changed);
  if (other) {
    mark(rows, height, was->from, was->end);
    was->from = m->y;
    was->end = m->seen & 1 ? m->y + (int)m->layer[0].height : m->y;
    mark(rows, height, was->from, was->end);
  }
  memcpy(was->pointer, pointer, sizeof pointer);

  for (u32 i = 1; i < LAYERS; i++) {
    if (!(m->seen & BIT(i))) continue;
    const struct drawing *d = &m->layer[i];
    const struct surface *s = &d->s;
    // (Too much to look at: it's always new.)
    bool all = s->n == 0 || (d->planar && d->luma.n == 0);
    if (!all) {
      const bool any = sums(s, &was->pages[i][0], changed);
      if (d->planar) all = sums(&d->luma, &was->pages[i][1], changed) || any;
      // (Rows that are longer than from one to the next have the next one's bytes, too.)
      else all = any && (d->scaled || d->upside || (d->ox + d->width) * d->cpp > s->stride);
      if (!any && !all) continue;
    }
    if (all) {
      mark(rows, height, d->y, (i64)d->y + d->h);
      continue;
    }
    const bool tiled = s->tiling == 1 || s->tiling == 5;
    const u64 high = tiled ? tile_height(s->tiling) : 1, bytes = s->stride * high, before = (u64)s->first * PAGE - s->at;
    for (u32 k = 0; k < s->n; k++) {
      if (!changed[k]) continue;
      const u64 at = before + (u64)k * PAGE, first = at / bytes * high, last = (at + PAGE - 1) / bytes * high + high - 1;
      mark(rows, height, (i64)d->y + (i64)first - d->oy, (i64)d->y + (i64)last - d->oy + 1);
    }
  }
}

/** What the picture is to be made of, and where that is. false: there's nothing to be seen. */
static bool find(struct card *c, struct making *m) {
  struct display *d = c->display;
  catch_up(c);
  struct pipe *p = lit(c);
  if (p == NULL) return false;
  const u32 source = peek(c, 0x6001c + (u32)p->i * 0x1000);
  m->to.width = (source >> 16) + 1, m->to.height = (source & 0xffff) + 1;
  if (m->to.width > WIDEST || m->to.height > WIDEST) return false;
  if (d->looked == NULL && (d->looked = calloc(1, sizeof *d->looked)) == NULL) bug("no memory for the picture");
  struct looked *was = d->looked;
  const u32 bottom = peek(c, 0x70034 + (u32)p->i * 0x1000);
  m->behind = argb(0, FIELD(bottom, 29, 22), FIELD(bottom, 19, 12), FIELD(bottom, 9, 2));
  m->seen = 0;
  for (int i = 1; i < LAYERS; i++) {
    if (!p->layer[i].on || !plane_drawing(c, p, i, &m->to, &m->layer[i])) continue;
    m->seen |= BIT(i);
    plane_pages(&m->layer[i], was->pages[i]);
  }
  m->covered = (m->seen & 2) && covers(&m->layer[1], &m->to);
  if (p->layer[0].on && pointer_drawing(c, p, &m->to, &m->layer[0])) {
    m->seen |= 1;
    find_pages(&m->layer[0].s, &was->pages[0][0], 0, m->layer[0].width, m->layer[0].width * 4);
  }
  return true;
}
/** All that's asked for with the pages the host's card brings: what they were asked for by has to be so still when they're there. */
static void asked(struct card *c, const struct making *m, u32 *words) {
  const struct pipe *p = lit(c);
  const u32 n = COUNT(((struct looked *)NULL)->asked);
  memset(words, 0, n * 4);
  if (p == NULL) return;
  words_of(c, p, m, words);
  const struct layer *l = &p->layer[0];
  words[n - 3] = l->on, words[n - 2] = l->live[CTL], words[n - 1] = l->live[CUR_FBC];
}
/** The same where video memory is the host's card's: it's asked for the pages, and they're there later. false: they aren't yet, unless `wait`. */
static bool find_there(struct card *c, struct making *m, bool wait, bool *lit_) {
  struct display *d = c->display;
  for (u32 tries = 0;; tries++) {
    if (d->fetching) {
      if (!host_fetched(c, wait)) return false;
      d->fetching = false;
      u32 now[COUNT(d->looked->asked)];
      catch_up(c);
      asked(c, m, now);
      if (tries == 3 || memcmp(now, d->looked->asked, sizeof now) == 0) return *lit_ = lit(c) != NULL, true;
    }
    if (!find(c, m)) return *lit_ = false, true;
    const u8 **at[LAYERS * 2];
    u32 n[LAYERS * 2], lists = 0;
    for (u32 i = 0; i < LAYERS; i++) {
      if (!(m->seen & BIT(i))) continue;
      at[lists] = d->looked->pages[i][0].at, n[lists++] = m->layer[i].s.n;
      if (i > 0 && m->layer[i].planar) at[lists] = d->looked->pages[i][1].at, n[lists++] = m->layer[i].luma.n;
    }
    asked(c, m, d->looked->asked);
    d->fetching = true;
    host_fetch(c, at, n, lists);
    if (!wait) return false;
  }
}

/** rows: only what has changed is made, and that says what it was; NULL: all is. later: it isn't waited for, and may be NULL for now. */
static const u32 *make(struct card *c, u32 *width, u32 *height, u8 *rows, bool *later) {
  static struct making making;
  struct making *m = &making;
  struct display *d = c->display;
  mix();
  if (c->host == NULL) {
    if (!find(c, m)) return NULL;
  } else {
    bool is = false;
    if (!find_there(c, m, later == NULL, &is)) return *later = true, NULL;
    if (!is) return NULL;
  }
  struct pipe *p = lit(c);
  struct looked *was = d->looked;
  *width = p->t.width;
  *height = p->t.height;
  // What the pipe makes, and then the monitor's picture, if that's another size.
  const size_t made = (size_t)m->to.width * m->to.height, shown_n = (size_t)*width * *height;
  if (d->picture_size < made + shown_n) {
    free(d->picture);
    d->picture_size = made + shown_n;
    d->picture = malloc(d->picture_size * sizeof *d->picture);
    if (d->picture == NULL) bug("no memory for the picture");
    was->good = false;
  }
  m->to.pixels = d->picture;
  pointer_place(p->layer[0].live[CURPOS], &m->x, &m->y);
  colors_of(c, p, &m->colors);

  static u8 all[WIDEST];
  if (rows != NULL) {
    memset(rows, 0, WIDEST);
    what_changed(c, was, p, m, rows);
  } else {
    memset(all, 1, sizeof all);
    rows = all;
  }
  // In pieces of so many rows, which are drawn by several threads if they're many. (All pages have to have been found, then.)
  m->pieces = 0;
  u32 n = 0;
  bool found = true;
  for (u32 i = 0; i < LAYERS; i++) found &= !(m->seen & BIT(i)) || (m->layer[i].s.n != 0 && (!m->layer[i].planar || m->layer[i].luma.n != 0));
  for (u32 y = 0; y < m->to.height; y++) {
    if (!rows[y]) continue;
    const u32 from = y;
    while (y < m->to.height && rows[y] && y - from < PIECE) y++;
    m->piece[m->pieces].from = (u16)from;
    m->piece[m->pieces++].end = (u16)y;
    n += y - from;
    y--;
  }
  void (*const piece)(void *, u32) =
#ifdef __x86_64__
      newer() ? piece_v3 :
#endif
              piece_any;
  if (found && n * m->to.width >= MANY) crew(piece, m, m->pieces);
  else
    for (u32 i = 0; i < m->pieces; i++) piece(m, i);

  u32 x = 0, y = 0, w = m->to.width, h = m->to.height;
  const bool fitted = scaler(c, p, 0, &x, &y, &w, &h);
  if (!fitted && w == *width && h == *height) return m->to.pixels;
  u32 *out = d->picture + made;
  if (n == 0) return out;
  // (Of a picture that's fitted all is new.)
  memset(rows, 1, WIDEST);
  memset(out, 0, shown_n * 4);
  static u32 column[65536];
  const u32 across = x < *width ? least_u32(w, *width - x) : 0;
  for (u32 i = 0; i < across; i++) column[i] = (u32)((u64)i * m->to.width / w);
  for (u32 row = 0; row < h && y + row < *height; row++) {
    const u32 *from = m->to.pixels + (size_t)((u64)row * m->to.height / h) * m->to.width;
    u32 *to = out + (size_t)(y + row) * *width + x;
    for (u32 i = 0; i < across; i++) to[i] = from[column[i]];
  }
  return out;
}
const u32 *display_picture(struct card *c, u32 *width, u32 *height) {
  // (Another one may be under way.)
  if (c->host != NULL && c->display->fetching) host_fetched(c, true), c->display->fetching = false;
  return make(c, width, height, NULL, NULL);
}
const u32 *display_look(struct card *c, u32 *width, u32 *height, const u8 **changed, bool *later) {
  static u8 rows[WIDEST];
  *later = false;
  const u32 *pixels = make(c, width, height, rows, later);
  *changed = NULL;
  if (pixels != NULL && memchr(rows, 1, *height) != NULL) *changed = rows;
  return pixels;
}
