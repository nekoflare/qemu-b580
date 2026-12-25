// A picture on the monitor made one pixel after the other, on every call all
// of it: what src/display_picture.c and src/display_color.c did before they
// were fast, and what they're held against (tests/screen.c).
#pragma once
#include "../src/display.h"
#include <stdlib.h>
#include <string.h>

// ----------------------------------------------------------------- memory

struct surface {
  struct card *c;
  u32 at, stride, tiling;
  /** Where the table of its pages is, if it goes by one (0: it doesn't): `at` is 0 then. */
  u32 table;
  /** The page that was looked at last. */
  u32 page;
  const u8 *bytes;
};
static struct surface surface_of(struct card *c, const struct layer *l, int layer) {
  const u32 at = layer_surface(l, layer), tiling = FIELD(l->live[CTL], 12, 10);
  const bool by_table = tiling != 0 && !(l->live[PLANE_MORE] >> 19 & 1);
  return (struct surface){.c = c, .at = by_table ? 0 : at, .table = by_table ? at : 0, .stride = layer_stride(l, layer), .tiling = tiling};
}
/** A page of the GGTT's, or NULL. (What's wrong has been said when the plane went on.) */
static const u8 *page_at(struct surface *s, u32 at) {
  const u32 page = at / PAGE;
  if (page != s->page || s->bytes == NULL) {
    s->page = page;
    u64 e = 0;
    if (s->table == 0) e = ggtt_peek(s->c, page);
    else ggtt_look(s->c, s->table + page * 8, &e, 8);
    const u64 to = e & 0xffffffffff000ull;
    s->bytes = (e & 3) == 3 && to < VRAM ? vram(s->c, to, PAGE, "the display") : NULL;
  }
  return s->bytes;
}
static void copy(struct surface *s, u8 *to, u32 at, u32 n) {
  const u8 *from = page_at(s, at);
  if (from != NULL) memcpy(to, from + at % PAGE, n);
  else memset(to, 0, n);
}
/** n bytes of row y, from byte x on. */
static void fetch(struct surface *s, u32 x, u32 y, u8 *to, u32 n) {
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

// ----------------------------------------------------------------- pixels

static u32 argb(u32 a, u32 r, u32 g, u32 b) { return a << 24 | r << 16 | g << 8 | b; }
static u32 clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u32)v; }
/** Half a float, 0 to 1, as 0 to 255. */
static u32 half8(u16 h) {
  const u32 e = (h >> 10) & 31, m = h & 1023;
  if (h >> 15 || e == 0) return 0;
  if (e >= 15) return 255;
  const u32 v = (1024 + m) * 255;
  const u32 shift = 25 - e;
  return (v + (1u << (shift - 1))) >> shift;
}
/** Y'CbCr of 8 bits, as BT.601 or 709 has it, all of its range or only TV's. */
static u32 yuv(int y, int u, int v, bool wide, bool full) {
  const int l = full ? (y << 16) : (y - 16) * 76309;
  const int k = full ? 224 : 255;
  u -= 128;
  v -= 128;
  // (Coefficients for TV's range; for the full one they're 224/255 of these.)
  const int rv = (wide ? 117504 : 104597) * k / 255, gu = (wide ? 13954 : 25675) * k / 255, gv = (wide ? 34903 : 53279) * k / 255,
            bu = (wide ? 138453 : 132201) * k / 255;
  return argb(255, clamp8((l + rv * v + 32768) >> 16), clamp8((l - gu * u - gv * v + 32768) >> 16), clamp8((l + bu * u + 32768) >> 16));
}

struct row {
  u32 format, color;
  bool swapped, wide, full;
};
/** A row's bytes as ARGB; chroma: the row of the plane that has it, if that's another. */
static void convert(const struct row *f, const u8 *from, const u8 *chroma, u32 *to, u32 n) {
  const u16 *half = (const u16 *)(const void *)from;
  const u32 *word = (const u32 *)(const void *)from;
  switch (f->format) {
  case 8:
    if (!f->swapped) return (void)memcpy(to, from, (size_t)n * 4);
    for (u32 i = 0; i < n; i++) to[i] = (word[i] & 0xff00ff00) | FIELD(word[i], 7, 0) << 16 | FIELD(word[i], 23, 16);
    return;
  case 4:
    for (u32 i = 0; i < n; i++) {
      const u32 v = word[i], a = (v >> 30) * 85;
      const u32 hi = FIELD(v, 29, 22), g = FIELD(v, 19, 12), lo = FIELD(v, 9, 2);
      to[i] = f->swapped ? argb(a, lo, g, hi) : argb(a, hi, g, lo);
    }
    return;
  case 12:
    for (u32 i = 0; i < n; i++) {
      const u32 a = half8(half[i * 4]), g = half8(half[i * 4 + 1]), b = half8(half[i * 4 + 2]), x = half8(half[i * 4 + 3]);
      to[i] = f->swapped ? argb(x, a, g, b) : argb(x, b, g, a);
    }
    return;
  case 28:
    for (u32 i = 0; i < n; i++) {
      const u32 v = half[i], r = v >> 11, g = (v >> 5) & 63, b = v & 31;
      to[i] = argb(255, r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2);
    }
    return;
  case 24:
    for (u32 i = 0; i < n; i++) to[i] = argb(255, from[i], from[i], from[i]);
    return;
  case 0: {
    // YUYV, UYVY, YVYU, VYUY: where Y, U and V are in four bytes.
    static const u8 order[4][3] = {{0, 1, 3}, {1, 0, 2}, {0, 3, 1}, {1, 2, 0}};
    const u8 *o = order[f->color & 3];
    for (u32 i = 0; i < n; i++) {
      const u8 *p = from + i / 2 * 4;
      to[i] = yuv(p[o[0] + i % 2 * 2], p[o[1]], p[o[2]], f->wide, f->full);
    }
    return;
  }
  case 16:
    for (u32 i = 0; i < n; i++) to[i] = yuv(from[i * 4 + 2], from[i * 4 + 1], from[i * 4], f->wide, f->full) & (0xffffff | (u32)from[i * 4 + 3] << 24);
    return;
  case 2:
    for (u32 i = 0; i < n; i++) to[i] = yuv(from[i], chroma ? chroma[i / 2 * 2] : 128, chroma ? chroma[i / 2 * 2 + 1] : 128, f->wide, f->full);
    return;
  case 6: case 10: case 14:
    for (u32 i = 0; i < n; i++)
      to[i] = yuv(from[i * 2 + 1], chroma ? chroma[i / 2 * 4 + 1] : 128, chroma ? chroma[i / 2 * 4 + 3] : 128, f->wide, f->full);
    return;
  default:
    // Something that isn't told apart here yet: grey, so that it's seen that there's a plane.
    for (u32 i = 0; i < n; i++) to[i] = 0xff808080;
  }
}

// ------------------------------------------------------------ one over another

enum alpha { OPAQUE = 0, PREMULTIPLIED = 2, STRAIGHT = 3 };
static void blend(u32 *under, const u32 *over, u32 n, enum alpha kind, u32 all) {
  if (kind == OPAQUE && all == 255) return (void)memcpy(under, over, (size_t)n * 4);
  for (u32 i = 0; i < n; i++) {
    const u32 v = over[i];
    const u32 a = kind == OPAQUE ? 255 : v >> 24;
    const u32 mine = kind == STRAIGHT ? a * all / 255 : all, rest = 255 - a * all / 255;
    const u32 u = under[i];
    if (rest == 0 && mine == 255) under[i] = v;
    else {
      u32 out = 0;
      for (u32 s = 0; s < 24; s += 8) {
        const u32 x = (((v >> s) & 255) * mine + ((u >> s) & 255) * rest + 127) / 255;
        out |= (x > 255 ? 255 : x) << s;
      }
      under[i] = out;
    }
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

/** Nothing is seen behind it: what's there needn't be drawn. */
static bool covers(const struct layer *l, const struct canvas *of) {
  return l->on && FIELD(l->live[CTL], 27, 23) == 8 && l->live[STRIDE] != 0 && l->live[POS] == 0 && FIELD(l->live[COLOR_CTL], 5, 4) < 2 &&
         !(l->live[KEYMSK] >> 31) && (l->live[SIZE] & 0xffff) + 1 >= of->width && (l->live[SIZE] >> 16) + 1 >= of->height;
}

enum { WIDEST = 8192 };
static void draw_plane(struct card *c, struct pipe *p, int layer, const struct canvas *to) {
  static u8 bytes[WIDEST * 8 + 16], chroma[WIDEST * 4 + 16];
  static u32 line[WIDEST], scaled[WIDEST];
  const struct layer *l = &p->layer[layer];
  const u32 ctl = l->live[CTL], cpp = format_bytes(ctl);
  struct surface s = surface_of(c, l, layer);
  if (cpp == 0 || s.stride == 0) return;
  // The rows with luma of a picture in two planes are another plane's, of this pipe (4 or 5: PLANE_CUS_CTL bit 30).
  const u32 cus = l->live[CUS_CTL], format = FIELD(ctl, 27, 23);
  const struct layer *luma = &p->layer[FIELD(cus, 30, 30) ? 5 : 4];
  const bool planar = (format == 2 || format == 6 || format == 10 || format == 14) && cus >> 31 && luma->on;
  if ((ctl & 1 << 19) != 0) return;
  struct surface y_surface = {.c = c};
  if (planar) y_surface = surface_of(c, luma, 1);

  u32 width = (l->live[SIZE] & 0xffff) + 1, height = (l->live[SIZE] >> 16) + 1;
  if (planar) width = (luma->live[SIZE] & 0xffff) + 1, height = (luma->live[SIZE] >> 16) + 1;
  if (width > WIDEST) width = WIDEST;
  const u32 ox = l->live[OFFSET] & 0xffff, oy = l->live[OFFSET] >> 16;
  u32 x = l->live[POS] & 0xffff, y = l->live[POS] >> 16, w = width, h = height;
  const bool is_scaled = scaler(c, p, (u32)layer, &x, &y, &w, &h);
  if (x >= to->width) return;
  const u32 shown = w < to->width - x ? w : to->width - x;

  const u32 color = l->live[COLOR_CTL];
  const struct row f = {
      .format = format, .swapped = ctl >> 20 & 1, .color = FIELD(ctl, 17, 16),
      .wide = FIELD(color, 19, 17) != 1, .full = color >> 28 & 1,
  };
  // PLANE_KEYMSK's bit 31: all of it is as clear as PLANE_KEYMAX's upper byte says.
  const u32 all = l->live[KEYMSK] >> 31 ? l->live[KEYMAX] >> 24 : 255;
  const enum alpha kind = FIELD(color, 5, 4) == 1 ? OPAQUE : FIELD(color, 5, 4);
  const u32 turned = FIELD(ctl, 1, 0);
  const bool upside = turned == 2, mirrored = ((ctl >> 8) & 1) != (turned == 2);
  // What needs nothing done to it goes straight to where it's shown.
  const bool plain = format == 8 && !f.swapped && kind == OPAQUE && all == 255 && !is_scaled && !mirrored;
  u32 last = ONES;
  for (u32 row = 0; row < h && y + row < to->height; row++) {
    u32 from = is_scaled ? (u32)((u64)row * height / h) : row;
    if (upside) from = height - 1 - from;
    if (plain) {
      fetch(&s, ox * 4, oy + from, (u8 *)(to->pixels + (size_t)(y + row) * to->width + x), shown * 4);
      continue;
    }
    if (from != last) {
      if (planar) {
        fetch(&y_surface, 0, (luma->live[OFFSET] >> 16) + from, bytes, width * cpp);
        fetch(&s, ox * cpp * 2, oy + from / 2, chroma, (width + 1) / 2 * 2 * cpp);
      } else
        fetch(&s, ox * cpp, oy + from, bytes, width * cpp);
      convert(&f, bytes, planar ? chroma : NULL, line, width);
      last = from;
    }
    const u32 *row_of = line;
    if (is_scaled || mirrored) {
      for (u32 i = 0; i < shown; i++) {
        const u32 k = is_scaled ? (u32)((u64)i * width / w) : i;
        scaled[i] = line[mirrored ? width - 1 - k : k];
      }
      row_of = scaled;
    }
    blend(to->pixels + (size_t)(y + row) * to->width + x, row_of, shown, kind, all);
  }
}
static void draw_pointer(struct card *c, struct pipe *p, const struct canvas *to) {
  const struct layer *l = &p->layer[0];
  const u32 size = pointer_size(l->live[CTL]), pos = l->live[CURPOS];
  if (size == 0) return;
  // (A sign and how far, each.)
  const int x = pos & 0x8000 ? -(int)(pos & 0x7fff) : (int)(pos & 0x7fff);
  const int y = pos >> 31 ? -(int)FIELD(pos, 30, 16) : (int)FIELD(pos, 30, 16);
  struct surface s = {.c = c, .at = layer_surface(l, 0), .stride = size * 4};
  const u32 height = l->live[CUR_FBC] >> 31 ? (l->live[CUR_FBC] & 0xff) + 1 : size;
  u32 line[256];
  for (u32 row = 0; row < height && row < size; row++) {
    const int at = y + (int)row;
    if (at < 0 || at >= (int)to->height) continue;
    const int skip = x < 0 ? -x : 0;
    if (skip >= (int)size || x + skip >= (int)to->width) return;
    u32 n = size - (u32)skip;
    if (n > to->width - (u32)(x + skip)) n = to->width - (u32)(x + skip);
    fetch(&s, 0, l->live[CTL] >> 15 & 1 ? size - 1 - row : row, (u8 *)line, size * 4);
    blend(to->pixels + (size_t)at * to->width + (u32)(x + skip), line + skip, n, PREMULTIPLIED, 255);
  }
}

/** With the tables that colors_of() made. */
static void slow_colors(const struct colors *o, u32 *pixels, size_t n) {
  if (!o->any) return;
  static const float one[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  const float *m = o->matrix ? o->m : one, *pre = o->pre, *post = o->post;
  u32 last = 0, was = 0;
  bool any = false;
  for (size_t i = 0; i < n; i++) {
    const u32 v = pixels[i] & 0xffffff;
    // (Neighbours are often the same.)
    if (any && v == last) {
      pixels[i] = was;
      continue;
    }
    const float r = o->in[0][v >> 16] + pre[0], g = o->in[1][v >> 8 & 0xff] + pre[1], b = o->in[2][v & 0xff] + pre[2];
    u32 to = 0;
    for (u32 k = 0; k < 3; k++) {
      const float f = m[k * 3] * r + m[k * 3 + 1] * g + m[k * 3 + 2] * b + post[k];
      const int step = (int)(f * (1024 - 1) + 0.5f);
      to = to << 8 | o->out[k][step < 0 ? 0 : step >= 1024 ? 1024 - 1 : step];
    }
    last = v;
    pixels[i] = was = to;
    any = true;
  }
}

static const u32 *slow_picture(struct card *c, u32 *width, u32 *height) {
  static struct {
    u32 *picture;
    size_t picture_size;
  } slow, *d = &slow;
  catch_up(c);
  struct pipe *p = lit(c);
  if (p == NULL) return NULL;
  const u32 source = peek(c, 0x6001c + (u32)p->i * 0x1000);
  struct canvas to = {.width = (source >> 16) + 1, .height = (source & 0xffff) + 1};
  if (to.width > WIDEST || to.height > WIDEST) return NULL;
  *width = p->t.width;
  *height = p->t.height;
  // What the pipe makes, and then the monitor's picture, if that's another size.
  const size_t made = (size_t)to.width * to.height, shown = (size_t)*width * *height;
  if (d->picture_size < made + shown) {
    free(d->picture);
    d->picture_size = made + shown;
    d->picture = malloc(d->picture_size * sizeof *d->picture);
    if (d->picture == NULL) bug("no memory for the picture");
  }
  to.pixels = d->picture;
  const u32 bottom = peek(c, 0x70034 + (u32)p->i * 0x1000);
  const u32 behind = argb(0, FIELD(bottom, 29, 22), FIELD(bottom, 19, 12), FIELD(bottom, 9, 2));
  // (It isn't where its POS says if a scaler has it. That was forgotten, and what had been drawn before was seen beside it.)
  if (!covers(&p->layer[1], &to) || scaler(c, p, 1, &(u32){0}, &(u32){0}, &(u32){0}, &(u32){0}))
    for (size_t i = 0; i < made; i++) to.pixels[i] = behind;
  for (int i = 1; i < LAYERS; i++)
    if (p->layer[i].on) draw_plane(c, p, i, &to);
  if (p->layer[0].on) draw_pointer(c, p, &to);
  static struct colors colors;
  colors_of(c, p, &colors);
  slow_colors(&colors, to.pixels, made);

  u32 x = 0, y = 0, w = to.width, h = to.height;
  const bool fitted = scaler(c, p, 0, &x, &y, &w, &h);
  if (!fitted && w == *width && h == *height) return to.pixels;
  u32 *out = d->picture + made;
  memset(out, 0, shown * 4);
  for (u32 row = 0; row < h && y + row < *height; row++)
    for (u32 i = 0; i < w && x + i < *width; i++)
      out[(size_t)(y + row) * *width + x + i] =
          to.pixels[(size_t)((u64)row * to.height / h) * to.width + (u64)i * to.width / w];
  return out;
}
