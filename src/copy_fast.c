// Copies and fills by whole pages, and by several threads. copy.c does them
// a piece of a row after the other, which is right about everything: that a
// command may read what it has written just before, that one page of memory may
// be there under two addresses, and where a fault is. This is for all others,
// which are nearly all there are. For a number of rows:
//
//   1. their pages are found, in the order that copy.c comes to them, so that
//      the same is said in the same order; if one isn't there, copy.c does
//      those rows up to it;
//   2. it's looked whether any page is written twice, or written and read:
//      copy.c does those rows then;
//   3. the order makes no difference now: pages are copied in whatever is
//      fast, by a crew if they're many.
//
// Within a page all tiles but X's are pieces of 64 bytes by 4 rows, each in 256
// bytes that lie in a row: four times 16 bytes by 4 rows.
#define _GNU_SOURCE
#include "copy.h"
#include "crew.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

/** Pages of one go, and its bands; what fewer bytes than that aren't divided for. */
enum { PAGES = 40000, BANDS = 1024, DIVIDED = 768 * KIB };
/** Holes in video memory's file are looked for in pieces of that. */
enum { A_HOLE = 64 * KIB };
/** What a page has of a picture in tiles at the most: 512 bytes by 8 rows of X's, 128 by 32 of the others. */
enum { ACROSS = 512, DOWN = 32 };

/** What's read or written, for finding a byte's page. */
struct face {
  /** NULL: rows of memory, `stride` bytes from one to the next, the first at `at`. */
  const struct tiling *tiling;
  u64 at, stride;
  /** In tiles: the first byte's column and row in the surface, and rows of tiles are `stride` apart. */
  u32 column;
  u64 row;
  /** Where a slice is in a tile; how many columns and rows a page has, by their bits; and where in it each 64 bytes, each four rows, are. */
  u32 slice, across_bits, down_bits;
  u16 across[8], down[8];
  bool x_tiles;
  /** Pages of a band, or of each row. */
  u32 pages;
};
/** Rows that are done as one: those of a picture in tiles that are in the same pages. */
struct band {
  u32 first, rows;
  /** Where in `pages` its own begin. */
  u32 to, from;
};
struct go {
  struct copying *k;
  const struct rows *w;
  struct face to, from;
  struct band bands[BANDS];
  u32 n, used;
  u8 *pages[PAGES];
  /** All that are written, once each, by the addresses they're found at, and all that are read. */
  struct {
    const u8 *at;
    u64 page;
  } written[PAGES];
  const u8 *read[PAGES];
  u32 written_n, read_n;
  /** The last page of memory's rows that's in those: later rows go on after it. */
  u64 to_last, from_last;
  /** The color, again and again; whether all its bytes are the same. */
  u8 line[PAGE + PATTERN];
  bool even;
};

// ------------------------------------------------------------ what's where

/** How a tiling's page is made up; false: not as it's known here. */
static bool page_of_tiles(struct face *f) {
  const struct tiling *t = f->tiling;
  if (strncmp(t->bits, "uuuuuuuuuvvv", 12) == 0) f->x_tiles = true;
  else if (strncmp(t->bits, "uuuuvvuu", 8) != 0) return false;
  for (u32 i = 0; i < 12; i++) {
    f->across_bits += t->bits[i] == 'u';
    f->down_bits += t->bits[i] == 'v';
  }
  if (f->x_tiles) return true;
  for (u32 i = 0; i < (1u << f->across_bits) / 64; i++) f->across[i] = t->across[i * 64] % PAGE;
  for (u32 i = 0; i < (1u << f->down_bits) / 4; i++) f->down[i] = t->down[i * 4] % PAGE;
  return true;
}
static bool face_of(struct face *f, const struct place_of *p, u64 width, u32 rows, bool write) {
  memset(f, 0, sizeof *f);
  const struct side *q = p->side;
  if (q == NULL || q->s.tiling == NULL) {
    f->at = q != NULL ? element_at(q, p->x, p->y) : p->at;
    f->stride = q != NULL ? q->s.pitch : p->stride;
    f->pages = (u32)((width + PAGE - 1) / PAGE) + 1;
    // (Rows that overlap are written in their order.)
    return !write || rows == 1 || f->stride >= width;
  }
  const struct surface *s = &q->s;
  const struct tiling *t = f->tiling = s->tiling;
  const u32 bits = t->u + t->v + t->r + t->s;
  if (s->base % PAGE != 0 || s->pitch % (1u << t->u) != 0 || !page_of_tiles(f)) return false;
  u32 z = q->layer + s->at[q->level].z;
  if (t->r > 0) {
    f->slice = t->deep[z & ((1u << t->r) - 1)];
    z >>= t->r;
  }
  const u64 column = (u64)(q->x + p->x + s->at[q->level].x) * s->bytes;
  f->at = s->base;
  f->stride = (u64)s->pitch << (bits - t->u);
  f->column = (u32)column;
  f->row = (u64)z * s->layer + (q->y + p->y + s->at[q->level].y);
  f->pages = (u32)((column % (1u << f->across_bits) + width - 1) >> f->across_bits) + 1;
  if (column + width > ONES) return false;
  // (Past its pitch a row goes on in the next row of tiles.)
  return !write || ((column + width - 1) >> t->u) - (column >> t->u) < s->pitch >> t->u;
}
/** The address of a byte of a picture in tiles. */
static u64 tile_at(const struct face *f, u32 column, u64 row) {
  const struct tiling *t = f->tiling;
  const u32 bits = t->u + t->v + t->r + t->s;
  return f->at + (row >> t->v) * f->stride + ((u64)(column >> t->u) << bits) +
         (f->slice | t->across[column & ((1u << t->u) - 1)] | t->down[row & ((1u << t->v) - 1)]);
}
static u64 row_at(const struct face *f, u32 row) { return f->at + row * f->stride; }
/** Rows from this one on that are in the same pages, if it's in tiles. */
static u32 rows_together(const struct face *f, u32 row, u32 most) {
  if (f->tiling == NULL) return most;
  const u32 down = 1u << f->down_bits;
  return least(most, down - (u32)((f->row + row) % down));
}

// ------------------------------------------------------------- 1. the pages

/** The page of a byte. (It's asked for by that one, which copy.c comes to first: of what else is in the page nothing is noted, or said.) */
static u8 *find(struct go *g, u64 at, bool write) {
  struct copying *k = g->k;
  u8 *p = reach_at(&k->reach, at, write);
  if (p != NULL) return p - at % PAGE;
  // It's a fault once copy.c has come to it.
  k->lost = true;
  k->writing = write;
  k->page = (at & 0xffffffffffffull) / PAGE;
  k->reach.faulted = false;
  return NULL;
}
/** The page of byte `x` of a row, for the band's list; `next`: the first byte that's in another one. False: it isn't there. */
static bool find_for(struct go *g, const struct face *f, u32 list, u32 row, u32 in_band, u64 x, u64 *next, bool write) {
  u8 *p;
  bool is_new = true;
  u64 page;
  if (f->tiling == NULL) {
    const u64 start = row_at(f, row), at = start + x;
    u64 *last = write ? &g->to_last : &g->from_last;
    if ((p = find(g, at, write)) == NULL) return false;
    page = at / PAGE + 1;
    list += in_band * f->pages + (u32)(at / PAGE - start / PAGE);
    *next = x + (PAGE - at % PAGE);
    is_new = page > *last;
    if (is_new) *last = page;
  } else {
    // (All the band's rows are in the first one's pages.)
    if (in_band > 0) return *next = ~0ull, true;
    const u32 column = f->column + (u32)x, wide = 1u << f->across_bits;
    const u64 at = tile_at(f, column, f->row + row);
    if ((p = find(g, at, write)) == NULL) return false;
    list += (column >> f->across_bits) - (f->column >> f->across_bits);
    *next = x + (wide - column % wide);
    page = at / PAGE + 1;
  }
  g->pages[list] = p;
  if (!is_new) return true;
  if (write) {
    g->written[g->written_n].at = p;
    g->written[g->written_n++].page = page;
  } else g->read[g->read_n++] = p;
  return true;
}
/** As copy.c comes to them: row after row, what's read before what's written. */
static bool find_all(struct go *g, const struct band *b) {
  const u64 width = g->w->width;
  for (u32 r = 0; r < b->rows; r++) {
    u64 from = g->w->color != NULL ? ~0ull : 0, to = 0;
    for (u64 x = 0; x < width; x = from < to ? from : to) {
      if (x == from && !find_for(g, &g->from, b->from, b->first + r, r, x, &from, false)) return false;
      if (x == to && !find_for(g, &g->to, b->to, b->first + r, r, x, &to, true)) return false;
    }
  }
  return true;
}

// ----------------------------------------------- 2. whether the order matters

/** Nothing that's written is written under another address, too, or read. */
static bool apart(const struct go *g) {
  // Mostly what's written is in order, and before or after all that's read.
  const u8 *low = g->written[0].at, *high = low, *first = (const u8 *)~(uintptr_t)0, *last = NULL;
  bool in_order = true;
  for (u32 i = 1; i < g->written_n; i++) {
    in_order &= g->written[i].at > high;
    high = g->written[i].at;
  }
  for (u32 i = 0; i < g->read_n; i++) {
    if (g->read[i] < first) first = g->read[i];
    if (g->read[i] > last) last = g->read[i];
  }
  if (in_order && (g->read_n == 0 || last < low || first > high)) return true;

  static const u8 *table[4 * PAGES];
  u32 size = 64;
  while (size < 2 * g->written_n) size *= 2;
  memset(table, 0, size * sizeof *table);
#define PLACE(p) (u32)(((uintptr_t)(p) / PAGE * 0x9e3779b97f4a7c15ull >> 32) & (size - 1))
  for (u32 i = 0; i < g->written_n; i++) {
    u32 at = PLACE(g->written[i].at);
    for (; table[at] != NULL; at = (at + 1) & (size - 1))
      if (table[at] == g->written[i].at) return false;
    table[at] = g->written[i].at;
  }
  for (u32 i = 0; i < g->read_n; i++)
    for (u32 at = PLACE(g->read[i]); table[at] != NULL; at = (at + 1) & (size - 1))
      if (table[at] == g->read[i]) return false;
#undef PLACE
  return true;
}

// ---------------------------------------------------- 3. bytes: rows of memory

/** Where n bytes of a row are, from byte `x` on; NULL: in two pages that don't lie side by side. */
static u8 *line_at(const struct go *g, const struct face *f, u32 list, const struct band *b, u32 r, u64 x, u32 n) {
  const u64 at = row_at(f, b->first + r) % PAGE + x;
  u8 *const *p = &g->pages[list + r * f->pages + at / PAGE];
  return at % PAGE + n <= PAGE || p[1] == p[0] + PAGE ? p[0] + at % PAGE : NULL;
}
static void line_copy(const struct go *g, const struct face *f, u32 list, const struct band *b, u32 r, u64 x, u32 n, u8 *bytes, bool write) {
  while (n > 0) {
    const u64 at = row_at(f, b->first + r) % PAGE + x;
    u8 *p = g->pages[list + r * f->pages + at / PAGE] + at % PAGE;
    const u32 part = least(n, PAGE - (u32)(at % PAGE));
    memcpy(write ? p : bytes, write ? bytes : p, part);
    x += part;
    bytes += part;
    n -= part;
  }
}
int mem_fd(struct card *c);
/**
 * Zeroes. Where nobody has written to video memory yet, as in most of what a driver clears, there are some already, and the host has given
 * no memory for them: it doesn't have to now. (What it has put in its swap isn't a hole to it.)
 */
static void zeroes(const struct go *g, u8 *to, u64 n) {
  const u8 *video = g->k->video;
  if (n < A_HOLE || g->k->reach.c->host != NULL || to < video || (u64)(to - video) >= VRAM) return (void)memset(to, 0, n);
  const u64 from = (u64)(to - video), end = from + n;
  for (u64 at = from; at < end;) {
    const off_t data = lseek(mem_fd(g->k->reach.c), (off_t)at, SEEK_DATA);
    if (data < 0 && errno != ENXIO) return (void)memset(to + (at - from), 0, end - at);
    if (data < 0 || (u64)data >= end) return;
    const u64 next = ((u64)data / A_HOLE + 1) * A_HOLE, until = next < end ? next : end;
    memset(to + ((u64)data - from), 0, until - (u64)data);
    at = until;
  }
}
/** What lies in a row on both sides is copied at once. */
static void some_bytes(const struct go *g, u8 *to, const u8 *from, u64 n, u32 phase) {
  if (n == 0) return;
  if (from != NULL) memcpy(to, from, n);
  else if (g->even && g->line[0] == 0) zeroes(g, to, n);
  else if (g->even) memset(to, g->line[0], n);
  else {
    // (As many whole patterns as there are in a line.)
    const u64 whole = PAGE / PATTERN * PATTERN;
    for (u64 i = 0; i < n; i += whole) memcpy(to + i, g->line + phase, n - i < whole ? n - i : whole);
  }
  copy_plain(g->k, to, n);
}
static void band_of_lines(const struct go *g, const struct band *b) {
  const u64 width = g->w->width;
  const bool copies = g->w->color == NULL;
  u8 *to = NULL;
  const u8 *from = NULL;
  u64 n = 0;
  u32 phase = 0;
  for (u32 r = 0; r < b->rows; r++) {
    const u64 t = row_at(&g->to, b->first + r) % PAGE, s = copies ? row_at(&g->from, b->first + r) % PAGE : 0;
    u8 *const *tp = &g->pages[b->to + r * g->to.pages], *const *sp = &g->pages[b->from + r * g->from.pages];
    for (u64 x = 0, part; x < width; x += part) {
      u8 *here = tp[(t + x) / PAGE] + (t + x) % PAGE;
      const u8 *there = NULL;
      part = PAGE - (t + x) % PAGE;
      if (copies) {
        there = sp[(s + x) / PAGE] + (s + x) % PAGE;
        if (PAGE - (s + x) % PAGE < part) part = PAGE - (s + x) % PAGE;
      }
      if (width - x < part) part = width - x;
      if (here != to + n || (copies ? there != from + n : (phase + n) % g->w->bytes != x % g->w->bytes)) {
        some_bytes(g, to, from, n, phase);
        to = here;
        from = there;
        n = 0;
        phase = (u32)(x % g->w->bytes);
      }
      n += part;
    }
  }
  some_bytes(g, to, from, n, phase);
}

// ----------------------------------------------------------------- and tiles

typedef u8 v32 __attribute__((vector_size(32), aligned(1)));
/** 64 bytes of four rows, and the 256 bytes that has in tiles. */
__attribute__((always_inline)) static inline void block(u8 *tile, u8 *const *rows, u32 at, bool in) {
  for (u32 half = 0; half < 2; half++, at += 32, tile += 128) {
    v32 a, b, c, d;
    if (in) {
      memcpy(&a, rows[0] + at, 32), memcpy(&b, rows[1] + at, 32), memcpy(&c, rows[2] + at, 32), memcpy(&d, rows[3] + at, 32);
    } else {
      memcpy(&a, tile, 32), memcpy(&c, tile + 32, 32), memcpy(&b, tile + 64, 32), memcpy(&d, tile + 96, 32);
    }
#define LOW(x, y) __builtin_shufflevector(x, y, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47)
#define HIGH(x, y) __builtin_shufflevector(x, y, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63)
    const v32 ab = LOW(a, b), cd = LOW(c, d), ab2 = HIGH(a, b), cd2 = HIGH(c, d);
    if (in) memcpy(tile, &ab, 32), memcpy(tile + 32, &cd, 32), memcpy(tile + 64, &ab2, 32), memcpy(tile + 96, &cd2, 32);
    else memcpy(rows[0] + at, &ab, 32), memcpy(rows[1] + at, &ab2, 32), memcpy(rows[2] + at, &cd, 32), memcpy(rows[3] + at, &cd2, 32);
  }
}
/** Columns [x1, x2) and rows [y1, y2) of a page in tiles, from or to `rows`, whose first bytes are column x1's. Gives which of its pieces of 512 bytes that has to do with, a bit each. */
__attribute__((always_inline)) static inline u32 page_piece(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2,
                                                            bool in) {
  u32 touched = 0;
  if (f->x_tiles) {
    for (u32 y = y1; y < y2; y++) {
      u8 *p = page + y * 512 + x1;
      memcpy(in ? p : rows[y - y1], in ? rows[y - y1] : p, x2 - x1);
      touched |= 1u << y;
    }
    return touched;
  }
  for (u32 y = y1, down; y < y2; y += down) {
    down = least(4 - y % 4, y2 - y);
    for (u32 x = x1, n; x < x2; x += n) {
      n = least(64 - x % 64, x2 - x);
      const u32 at = (f->slice % PAGE) | f->down[y / 4] | f->across[x / 64];
      touched |= 1u << at / 512;
      if (n == 64 && down == 4) {
        block(page + at, rows + (y - y1), x - x1, in);
        continue;
      }
      for (u32 i = 0; i < down; i++)
        for (u32 a = x, part; a < x + n; a += part) {
          part = least(16 - a % 16, x + n - a);
          u8 *p = page + at + a % 64 / 16 * 64 + (y + i) % 4 * 16 + a % 16, *q = rows[y + i - y1] + (a - x1);
          if (part == 16) memcpy(in ? p : q, in ? q : p, 16);
          else memcpy(in ? p : q, in ? q : p, part);
        }
    }
  }
  return touched;
}
typedef u32 piece_fn(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2);
static u32 piece_in(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2) { return page_piece(page, f, rows, x1, x2, y1, y2, true); }
static u32 piece_out(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2) { return page_piece(page, f, rows, x1, x2, y1, y2, false); }
static piece_fn *into_page = piece_in, *out_of_page = piece_out;
#ifdef __x86_64__
__attribute__((target("avx2"))) static u32 piece_in_v3(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2) {
  return page_piece(page, f, rows, x1, x2, y1, y2, true);
}
__attribute__((target("avx2"))) static u32 piece_out_v3(u8 *page, const struct face *f, u8 *const *rows, u32 x1, u32 x2, u32 y1, u32 y2) {
  return page_piece(page, f, rows, x1, x2, y1, y2, false);
}
#endif

static void touched_plain(const struct go *g, const u8 *page, u32 touched) {
  if (touched == 0xff) return copy_plain(g->k, page, PAGE);
  for (; touched != 0; touched &= touched - 1) copy_plain(g->k, page + (u32)__builtin_ctz(touched) * 512, 512);
}
/** Whether a page of one is a page of the other, byte for byte. */
static bool alike(const struct go *g) {
  const struct face *a = &g->to, *b = &g->from;
  return a->tiling != NULL && b->tiling != NULL && a->x_tiles == b->x_tiles && a->across_bits == b->across_bits &&
         a->across_bits + a->down_bits == 12 && memcmp(a->across, b->across, sizeof a->across) == 0 &&
         memcmp(a->down, b->down, sizeof a->down) == 0 && (a->column ^ b->column) % (1u << a->across_bits) == 0 &&
         (a->row ^ b->row) % (1u << a->down_bits) == 0;
}
static void band_into_tiles(const struct go *g, const struct band *b) {
  const struct face *t = &g->to, *f = &g->from;
  const u32 wide = 1u << t->across_bits, y1 = (u32)((t->row + b->first) % (1u << t->down_bits)), y2 = y1 + b->rows;
  const bool same = g->w->color == NULL && alike(g), full = y1 == 0 && y2 == 1u << t->down_bits && t->across_bits + t->down_bits == 12;
  _Alignas(32) u8 held[DOWN][ACROSS];
  u8 *rows[DOWN];
  u32 page = b->to;
  for (u64 x = 0; x < g->w->width; page++) {
    const u32 x1 = (t->column + (u32)x) % wide;
    const u32 n = g->w->width - x < wide - x1 ? (u32)(g->w->width - x) : wide - x1;
    u8 *to = g->pages[page];
    const bool whole = full && n == wide;
    if (g->w->color != NULL) {
      if (whole) {
        some_bytes(g, to, NULL, PAGE, 0);
        x += n;
        continue;
      }
      for (u32 r = 0; r < b->rows; r++) rows[r] = (u8 *)g->line + x1 % 16;
    } else if (f->tiling == NULL) {
      for (u32 r = 0; r < b->rows; r++) {
        rows[r] = line_at(g, f, b->from, b, r, x, n);
        if (rows[r] == NULL) line_copy(g, f, b->from, b, r, x, n, rows[r] = held[r], false);
      }
    } else {
      const u32 from_wide = 1u << f->across_bits, down = (u32)((f->row + b->first) % (1u << f->down_bits));
      if (same && whole) {
        some_bytes(g, to, g->pages[b->from + (page - b->to)], PAGE, 0);
        x += n;
        continue;
      }
      for (u32 done = 0, part; done < n; done += part) {
        const u32 column = f->column + (u32)x + done, at = column % from_wide;
        part = least(n - done, from_wide - at);
        for (u32 r = 0; r < b->rows; r++) rows[r] = held[r] + done;
        out_of_page(g->pages[b->from + (column >> f->across_bits) - (f->column >> f->across_bits)], f, rows, at, at + part, down, down + b->rows);
      }
      for (u32 r = 0; r < b->rows; r++) rows[r] = held[r];
    }
    touched_plain(g, to, into_page(to, t, rows, x1, x1 + n, y1, y2));
    x += n;
  }
}
static void band_out_of_tiles(const struct go *g, const struct band *b) {
  const struct face *t = &g->to, *f = &g->from;
  const u32 wide = 1u << f->across_bits, y1 = (u32)((f->row + b->first) % (1u << f->down_bits));
  _Alignas(32) u8 held[DOWN][ACROSS];
  u8 *rows[DOWN];
  u32 page = b->from;
  for (u64 x = 0; x < g->w->width; page++) {
    const u32 x1 = (f->column + (u32)x) % wide;
    const u32 n = g->w->width - x < wide - x1 ? (u32)(g->w->width - x) : wide - x1;
    for (u32 r = 0; r < b->rows; r++)
      if ((rows[r] = line_at(g, t, b->to, b, r, x, n)) == NULL) rows[r] = held[r];
    out_of_page(g->pages[page], f, rows, x1, x1 + n, y1, y1 + b->rows);
    for (u32 r = 0; r < b->rows; r++)
      if (rows[r] == held[r]) line_copy(g, t, b->to, b, r, x, n, held[r], true);
    x += n;
  }
  // (A row at a time, of what's in each page.)
  for (u32 r = 0; r < b->rows; r++) {
    const u64 at = row_at(t, b->first + r) % PAGE;
    for (u64 x = 0, part; x < g->w->width; x += part) {
      part = PAGE - (at + x) % PAGE;
      if (part > g->w->width - x) part = g->w->width - x;
      copy_plain(g->k, g->pages[b->to + r * t->pages + (at + x) / PAGE] + (at + x) % PAGE, part);
    }
  }
}

// ------------------------------------------------------------------- a go

static void do_band(void *arg, u32 i) {
  const struct go *g = arg;
  const struct band *b = &g->bands[i];
  if (g->to.tiling != NULL) band_into_tiles(g, b);
  else if (g->from.tiling != NULL) band_out_of_tiles(g, b);
  else band_of_lines(g, b);
}
u32 copy_fast(struct copying *k, const struct rows *w, u32 first, u32 rows, u64 most) {
  static struct go go;
  struct go *g = &go;
  if (k->slowly || k->lost || copy_slowly) return 0;
#ifdef __x86_64__
  if (into_page == piece_in && __builtin_cpu_supports("avx2")) into_page = piece_in_v3, out_of_page = piece_out_v3;
#endif
  g->k = k;
  g->w = w;
  g->n = g->used = g->written_n = g->read_n = 0;
  g->to_last = g->from_last = 0;
  // (A color comes from nowhere.)
  memset(&g->from, 0, sizeof g->from);
  if (!face_of(&g->to, &w->to, w->width, rows, true) || (w->color == NULL && !face_of(&g->from, &w->from, w->width, rows, false))) {
    k->slowly = true;
    return 0;
  }
  if (w->color != NULL) {
    memcpy(g->line, w->color, PATTERN);
    g->even = memcmp(g->line, g->line + 1, PATTERN - 1) == 0;
    // (Of one that's even a line is only for the edges of tiles.)
    const u32 all = g->even ? ACROSS + PATTERN : sizeof g->line;
    for (u32 has = PATTERN; has < all; has *= 2) memcpy(g->line + has, g->line, least(has, all - has));
  }

  u32 done = 0;
  while (done < rows && g->n < BANDS && done * w->width < most) {
    // (Of rows of memory as many as make a piece of work.)
    const u64 piece = 256 * KIB / w->width;
    u32 n = least(rows - done, piece < 1 ? 1 : piece < DOWN * 2 ? (u32)piece : DOWN * 2);
    n = rows_together(&g->to, first + done, n);
    if (w->color == NULL) n = rows_together(&g->from, first + done, n);
    struct band *b = &g->bands[g->n];
    *b = (struct band){.first = first + done, .rows = n, .to = g->used};
    b->from = b->to + g->to.pages * (g->to.tiling != NULL ? 1 : n);
    const u32 end = b->from + (w->color != NULL ? 0 : g->from.pages * (g->from.tiling != NULL ? 1 : n));
    if (end > PAGES) break;
    const u32 written_n = g->written_n, read_n = g->read_n;
    if (!find_all(g, b)) {
      g->written_n = written_n;
      g->read_n = read_n;
      break;
    }
    g->used = end;
    g->n++;
    done += n;
  }
  if (g->n == 0) return 0;
  if (!apart(g)) {
    k->slowly = true;
    return 0;
  }
  if (done * w->width >= DIVIDED) crew(do_band, g, g->n);
  else
    for (u32 i = 0; i < g->n; i++) do_band(g, i);
  return done;
}
