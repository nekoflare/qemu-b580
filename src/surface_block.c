// Compressed textures: blocks of four by four texels, as Direct3D's
// documentation of BC1 to BC7 has them ("Texture Block Compression in Direct3D
// 11", "BC6H Format", "BC7 Format").
#include "render.h"

static void color565(u32 v, u8 out[3]) {
  const u32 r = v >> 11, g = v >> 5 & 63, b = v & 31;
  out[0] = (u8)(r << 3 | r >> 2);
  out[1] = (u8)(g << 2 | g >> 4);
  out[2] = (u8)(b << 3 | b >> 2);
}
/** Two colors, and two between them; or one, and nothing at all (`three`: if the first isn't the larger). */
static void block_color(const u8 *b, u32 n, bool three, u8 out[4]) {
  const u32 c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
  const u32 which = (u32)b[4 + n / 4] >> n % 4 * 2 & 3;
  u8 a[3], z[3];
  color565(c0, a);
  color565(c1, z);
  out[3] = 255;
  for (int i = 0; i < 3; i++)
    if (which < 2) out[i] = which == 0 ? a[i] : z[i];
    else if (!three || c0 > c1) out[i] = (u8)(which == 2 ? (2 * a[i] + z[i] + 1) / 3 : (a[i] + 2 * z[i] + 1) / 3);
    else {
      out[i] = (u8)(which == 2 ? (a[i] + z[i] + 1) / 2 : 0);
      if (which == 3) out[3] = 0;
    }
}
/** A channel of its own: two ends, and six or four values between them. */
static float block_alpha(const u8 *b, u32 n, bool with_sign) {
  u64 bits = 0;
  memcpy(&bits, b + 2, 6);
  const u32 which = (u32)(bits >> n * 3) & 7;
  float a, z;
  if (with_sign) {
    a = (float)(i32)(int8_t)b[0] / 127;
    z = (float)(i32)(int8_t)b[1] / 127;
    if (a < -1) a = -1;
    if (z < -1) z = -1;
  } else {
    a = (float)b[0] / 255;
    z = (float)b[1] / 255;
  }
  const bool six = with_sign ? (int8_t)b[0] > (int8_t)b[1] : b[0] > b[1];
  if (which < 2) return which == 0 ? a : z;
  if (six) return ((float)(8 - which) * a + (float)(which - 1) * z) / 7;
  if (which >= 6) return which == 7 ? 1 : with_sign ? -1 : 0;
  return ((float)(6 - which) * a + (float)(which - 1) * z) / 5;
}

// ---------------------------------------------------------------- BC7 and BC6H

/** Which of two parts of a block each texel is in, a bit each; and of three, two bits each. */
static const u16 PARTS_2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80, 0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce, 0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a, 0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c, 0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22,
};
static const u32 PARTS_3[64] = {
    0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8, 0xa5a50000, 0xa0a05050, 0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500, 0xaaaa5500,
    0x90909090, 0x94949494, 0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054, 0xa5a5a500, 0x55a0a0a0, 0xa8a85454, 0x6a6a4040,
    0xa4a45000, 0x1a1a0500, 0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414, 0x50a4a450, 0x6a5a0200, 0xa9a58000,
    0x5090a0a8, 0xa8a09050, 0x24242424, 0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50, 0x500aa550, 0xaaaa4444, 0x66660000, 0xa5a0a5a0,
    0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600, 0xaa444444, 0x54a854a8, 0x95809580, 0x96969600, 0xa85454a8, 0x80959580, 0xaa141414,
    0x96960000, 0xaaaa1414, 0xa05050a0, 0xa0a5a5a0, 0x96000000, 0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254,
};
/** The texel of the second part (and the third) whose index has a bit less. */
static const u8 ANCHOR_2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8,  2,  2,  8,
                                8,  15, 2,  8,  2,  2,  8,  8,  2,  2,  15, 15, 6,  8,  2,  8,  15, 15, 2, 8,  2,  2,
                                2,  15, 15, 6,  6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2, 15};
static const u8 ANCHOR_3A[64] = {3, 3, 15, 15, 8, 3, 15, 15, 8,  8,  6,  6,  6,  5,  3,  3, 3, 3, 8,  15, 3,  3,
                                 6, 10, 5, 8,  8, 6, 8,  5,  15, 15, 8,  15, 3,  5,  6,  10, 8, 15, 15, 3,  15, 5,
                                 15, 15, 15, 15, 3, 15, 5, 5, 5, 8,  5,  10, 5,  10, 8,  13, 15, 12, 3,  3};
static const u8 ANCHOR_3B[64] = {15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,  15, 8,  15, 3,  15, 8,
                                 15, 8,  3,  15, 6,  10, 15, 15, 10, 8,  15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15,
                                 3,  6,  6,  8,  15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8};
static const u8 WEIGHTS_2[4] = {0, 21, 43, 64}, WEIGHTS_3[8] = {0, 9, 18, 27, 37, 46, 55, 64},
                WEIGHTS_4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
static u32 weight(u32 bits, u32 i) { return bits == 2 ? WEIGHTS_2[i] : bits == 3 ? WEIGHTS_3[i] : WEIGHTS_4[i]; }

struct bits {
  u64 low, high;
  u32 at;
};
static u32 take(struct bits *b, u32 n) {
  if (n == 0) return 0;
  const u32 at = b->at;
  b->at += n;
  u64 v = at >= 64 ? b->high >> (at - 64) : b->low >> at;
  if (at < 64 && at + n > 64) v |= b->high << (64 - at);
  return (u32)(v & ((1u << n) - 1));
}
/** Texel n's index: they're one after the other, and the first of each part has a bit less. */
static u32 index_of(struct bits *b, u32 n, u32 size, const u8 *anchors, u32 parts) {
  u32 out = 0;
  for (u32 i = 0; i <= n; i++) {
    bool less = i == 0;
    for (u32 p = 0; p + 1 < parts; p++) less |= i == anchors[p];
    out = take(b, less ? size - 1 : size);
  }
  return out;
}
static u32 part_of(u32 parts, u32 shape, u32 n) {
  return parts == 1 ? 0 : parts == 2 ? (u32)PARTS_2[shape] >> n & 1 : PARTS_3[shape] >> n * 2 & 3;
}

static void bc7(const u8 *block, u32 n, float out[4]) {
  // Parts, bits of the shape's number, of the rotation, of which index is whose, of color, of alpha, whether each end or each part has one
  // more bit for all, and how many bits indices have.
  static const u8 MODES[8][9] = {
      {3, 4, 0, 0, 4, 0, 1, 3, 0}, {2, 6, 0, 0, 6, 0, 2, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 2, 0}, {2, 6, 0, 0, 7, 0, 1, 2, 0},
      {1, 0, 2, 1, 5, 6, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 2, 2}, {1, 0, 0, 0, 7, 7, 1, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 2, 0},
  };
  struct bits b = {0};
  memcpy(&b.low, block, 8);
  memcpy(&b.high, block + 8, 8);
  u32 mode = 0;
  while (mode < 8 && take(&b, 1) == 0) mode++;
  if (mode == 8) {
    // (Reserved: nothing.)
    out[0] = out[1] = out[2] = out[3] = 0;
    return;
  }
  const u8 *m = MODES[mode];
  const u32 parts = m[0], shape = take(&b, m[1]), rotation = take(&b, m[2]), other = take(&b, m[3]);
  u32 ends[3][2][4];
  for (u32 c = 0; c < 4; c++)
    for (u32 p = 0; p < parts; p++)
      for (u32 e = 0; e < 2; e++) ends[p][e][c] = c < 3 ? take(&b, m[4]) : m[5] > 0 ? take(&b, m[5]) : 255;
  u32 color = m[4], alpha = m[5];
  if (m[6] > 0) {
    u32 one = 0;
    for (u32 p = 0; p < parts; p++)
      for (u32 e = 0; e < 2; e++) {
        if (m[6] == 1 || e == 0) one = take(&b, 1);
        for (u32 c = 0; c < (alpha > 0 ? 4u : 3u); c++) ends[p][e][c] = ends[p][e][c] << 1 | one;
      }
    color++;
    if (alpha > 0) alpha++;
  }
  for (u32 p = 0; p < parts; p++)
    for (u32 e = 0; e < 2; e++)
      for (u32 c = 0; c < 4; c++) {
        const u32 size = c < 3 ? color : alpha;
        if (size == 0) continue;
        const u32 v = ends[p][e][c] << (8 - size);
        ends[p][e][c] = v | v >> size;
      }
  const u8 anchors[2] = {parts == 2 ? ANCHOR_2[shape] : ANCHOR_3A[shape], ANCHOR_3B[shape]};
  struct bits second = b;
  second.at += 16 * m[7] - parts;
  const u32 i1 = index_of(&b, n, m[7], anchors, parts);
  const u32 i2 = m[8] > 0 ? index_of(&second, n, m[8], anchors, 1) : i1;
  const u32 w1 = weight(m[7], i1), w2 = m[8] > 0 ? weight(m[8], i2) : w1;
  const u32 wc = other ? w2 : w1, wa = m[8] > 0 ? (other ? w1 : w2) : w1;
  const u32 part = part_of(parts, shape, n);
  u32 v[4];
  for (u32 c = 0; c < 4; c++) {
    const u32 w = c < 3 ? wc : wa;
    v[c] = ((64 - w) * ends[part][0][c] + w * ends[part][1][c] + 32) >> 6;
  }
  if (rotation > 0) {
    const u32 was = v[3];
    v[3] = v[rotation - 1];
    v[rotation - 1] = was;
  }
  for (u32 c = 0; c < 4; c++) out[c] = (float)v[c] / 255;
}

/** BC6H's modes: how many bits its ends have, those the others differ from the first by, and where each bit is, in the order they come:
 *  which end (w, x, y, z) of which color, from which bit to which. */
struct mode6 {
  u8 id, parts, ends, r, g, b;
  bool differ;
  const char *order;
};
static const struct mode6 MODES_6[] = {
    {0x00, 2, 10, 5, 5, 5, true, "gy4 by4 bz4 rw90 gw90 bw90 rx40 gz4 gy30 gx40 bz0 gz30 bx40 bz1 by30 ry40 bz2 rz40 bz3"},
    {0x01, 2, 7, 6, 6, 6, true, "gy5 gz4 gz5 rw60 bz0 bz1 by4 gw60 by5 bz2 gy4 bw60 bz3 bz5 bz4 rx50 gy30 gx50 gz30 bx50 by30 ry50 rz50"},
    {0x02, 2, 11, 5, 4, 4, true, "rw90 gw90 bw90 rx40 rwa gy30 gx30 gwa bz0 gz30 bx30 bwa bz1 by30 ry40 bz2 rz40 bz3"},
    {0x06, 2, 11, 4, 5, 4, true, "rw90 gw90 bw90 rx30 rwa gz4 gy30 gx40 gwa gz30 bx30 bwa bz1 by30 ry30 bz0 bz2 rz30 gy4 bz3"},
    {0x0a, 2, 11, 4, 4, 5, true, "rw90 gw90 bw90 rx30 rwa by4 gy30 gx30 gwa bz0 gz30 bx40 bwa by30 ry30 bz1 bz2 rz30 bz4 bz3"},
    {0x0e, 2, 9, 5, 5, 5, true, "rw80 by4 gw80 gy4 bw80 bz4 rx40 gz4 gy30 gx40 bz0 gz30 bx40 bz1 by30 ry40 bz2 rz40 bz3"},
    {0x12, 2, 8, 6, 5, 5, true, "rw70 gz4 by4 gw70 bz2 gy4 bw70 bz3 bz4 rx50 gy30 gx40 bz0 gz30 bx40 bz1 by30 ry50 rz50"},
    {0x16, 2, 8, 5, 6, 5, true, "rw70 bz0 by4 gw70 gy5 gy4 bw70 gz5 bz4 rx40 gz4 gy30 gx50 gz30 bx40 bz1 by30 ry40 bz2 rz40 bz3"},
    {0x1a, 2, 8, 5, 5, 6, true, "rw70 bz1 by4 gw70 by5 gy4 bw70 bz5 bz4 rx40 gz4 gy30 gx40 bz0 gz30 bx50 by30 ry40 bz2 rz40 bz3"},
    {0x1e, 2, 6, 6, 6, 6, false,
     "rw50 gz4 bz0 bz1 by4 gw50 gy5 by5 bz2 gy4 bw50 gz5 bz3 bz5 bz4 rx50 gy30 gx50 gz30 bx50 by30 ry50 rz50"},
    {0x03, 1, 10, 10, 10, 10, false, "rw90 gw90 bw90 rx90 gx90 bx90"},
    {0x07, 1, 11, 9, 9, 9, true, "rw90 gw90 bw90 rx80 rwa gx80 gwa bx80 bwa"},
    {0x0b, 1, 12, 8, 8, 8, true, "rw90 gw90 bw90 rx70 rwab gx70 gwab bx70 bwab"},
    {0x0f, 1, 16, 4, 4, 4, true, "rw90 gw90 bw90 rx30 rwaf gx30 gwaf bx30 bwaf"},
};
static u32 digit(char c) { return c >= 'a' ? (u32)(c - 'a') + 10 : (u32)(c - '0'); }
static i32 signed_of(u32 v, u32 bits) { return (i32)(v << (32 - bits)) >> (32 - bits); }
static i32 whole6(i32 v, u32 bits, bool with_sign) {
  if (!with_sign) return bits >= 15 ? v : v == 0 ? 0 : v == (i32)(1u << bits) - 1 ? 0xffff : ((v << 16) + 0x8000) >> bits;
  if (bits >= 16) return v;
  const bool below = v < 0;
  if (below) v = -v;
  const i32 x = v == 0 ? 0 : v >= (1 << (bits - 1)) - 1 ? 0x7fff : ((v << 15) + 0x4000) >> (bits - 1);
  return below ? -x : x;
}
static void bc6(const u8 *block, u32 n, bool with_sign, float out[4]) {
  struct bits b = {0};
  memcpy(&b.low, block, 8);
  memcpy(&b.high, block + 8, 8);
  u32 id = take(&b, 2);
  if (id >= 2) id |= take(&b, 3) << 2;
  const struct mode6 *m = NULL;
  for (u32 i = 0; i < COUNT(MODES_6); i++)
    if (MODES_6[i].id == id) m = &MODES_6[i];
  out[0] = out[1] = out[2] = 0;
  out[3] = 1;
  if (m == NULL) return;
  u32 ends[4][3] = {{0}};
  for (const char *p = m->order; *p != 0;) {
    const u32 c = *p == 'r' ? 0 : *p == 'g' ? 1 : 2;
    const u32 e = (u32)(p[1] - 'w');
    const u32 one = digit(p[2]);
    const bool two = p[3] != ' ' && p[3] != 0;
    const u32 last = two ? digit(p[3]) : one;
    // (From the lowest on if they're written so: "90" is 9 down to 0, whose lowest comes first; "ab" bits 11 and 10, whose highest does.)
    if (one >= 10) for (u32 bit = last + 1; bit-- > one;) ends[e][c] |= take(&b, 1) << bit;
    else for (u32 bit = last; bit <= one; bit++) ends[e][c] |= take(&b, 1) << bit;
    p += two ? 4 : 3;
    if (*p == ' ') p++;
  }
  const u32 shape = m->parts == 2 ? take(&b, 5) : 0;
  const u32 size[3] = {m->r, m->g, m->b};
  i32 v[4][3];
  for (u32 e = 0; e < m->parts * 2u; e++)
    for (u32 c = 0; c < 3; c++) {
      if (e == 0) v[e][c] = with_sign ? signed_of(ends[e][c], m->ends) : (i32)ends[e][c];
      else if (m->differ) {
        const u32 sum = (ends[0][c] + (u32)signed_of(ends[e][c], size[c])) & ((1u << m->ends) - 1);
        v[e][c] = with_sign ? signed_of(sum, m->ends) : (i32)sum;
      } else
        v[e][c] = with_sign ? signed_of(ends[e][c], size[c]) : (i32)ends[e][c];
    }
  const u32 bits = m->parts == 2 ? 3 : 4;
  const u8 anchors[1] = {ANCHOR_2[shape]};
  const u32 w = weight(bits, index_of(&b, n, bits, anchors, m->parts));
  const u32 part = part_of(m->parts, shape, n) * 2;
  for (u32 c = 0; c < 3; c++) {
    const i32 x = whole6(v[part][c], m->ends, with_sign), y = whole6(v[part + 1][c], m->ends, with_sign);
    const i32 mid = (x * (i32)(64 - w) + y * (i32)w + 32) >> 6;
    if (!with_sign) out[c] = half_to_float((u16)(mid * 31 >> 6));
    else out[c] = half_to_float((u16)(mid < 0 ? 0x8000 | (-mid * 31 >> 5) : mid * 31 >> 5));
  }
}

void block_decode(const struct format *f, const u8 *b, u32 x, u32 y, union texel *t) {
  const u32 n = y * 4 + x;
  u8 c[4] = {0, 0, 0, 255};
  *t = (union texel){{0, 0, 0, 1}};
  switch (f->codec) {
  case BC1: block_color(b, n, true, c); break;
  case BC2:
    block_color(b + 8, n, false, c);
    c[3] = (u8)((b[n / 2] >> n % 2 * 4 & 15) * 17);
    break;
  case BC3: block_color(b + 8, n, false, c); break;
  case BC4: t->f[0] = block_alpha(b, n, f->c[0].type == CH_SN); return;
  case BC5:
    t->f[0] = block_alpha(b, n, f->c[0].type == CH_SN);
    t->f[1] = block_alpha(b + 8, n, f->c[0].type == CH_SN);
    return;
  case BC6_7:
    if (f->c[0].type == CH_UN) bc7(b, n, t->f);
    else {
      bc6(b, n, f->c[0].type == CH_SF, t->f);
      return;
    }
    break;
  default: return;
  }
  if (f->codec != BC6_7)
    for (int i = 0; i < 4; i++) t->f[i] = (float)c[i] / 255;
  if (f->codec == BC3) t->f[3] = block_alpha(b, n, false);
  // (DXT1 without alpha.)
  if (strncmp(f->name, "DXT1", 4) == 0) t->f[3] = 1;
  if (f->srgb)
    for (int i = 0; i < 3; i++) t->f[i] = srgb_to_linear(t->f[i]);
}

// ------------------------------------------------------- a block at a time
//
// The same for all sixteen texels, for whoever keeps blocks (sampler_lanes.c):
// what they have in common is worked out once.

/** Four components at once. */
/** (The upper four are nothing: any x86-64 CPU can multiply these.) */
typedef u16 small8 __attribute__((vector_size(16)));

/** BC1's colors, or those of BC2 and BC3 (not `three`). linear: of sRGB. */
static void colors_all(const u8 *b, bool three, bool opaque, bool linear, union texel t[16]) {
  const u32 c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
  const float *const part = linear ? texel_linear : texel_eighth;
  u8 e[4][3] = {{0}};
  color565(c0, e[0]);
  color565(c1, e[1]);
  const bool four_of = !three || c0 > c1;
  for (int i = 0; i < 3; i++) {
    e[2][i] = (u8)(four_of ? (2 * e[0][i] + e[1][i] + 1) / 3 : (e[0][i] + e[1][i] + 1) / 2);
    e[3][i] = (u8)(four_of ? (e[0][i] + 2 * e[1][i] + 1) / 3 : 0);
  }
  union texel all[4];
  for (int k = 0; k < 4; k++) all[k] = (union texel){{part[e[k][0]], part[e[k][1]], part[e[k][2]], k == 3 && !four_of && !opaque ? 0 : 1}};
  u32 which;
  memcpy(&which, b + 4, 4);
  for (int n = 0; n < 16; n++) t[n] = all[which >> n * 2 & 3];
}
/** A channel of its own, put in component i. */
static void alpha_all(const u8 *b, bool with_sign, int i, union texel t[16]) {
  // (Of a block with each index once, the first eight texels are all there is.)
  u8 each[8] = {b[0], b[1], 0x88, 0xc6, 0xfa};
  float all[8];
  for (u32 n = 0; n < 8; n++) all[n] = block_alpha(each, n, with_sign);
  u64 which = 0;
  memcpy(&which, b + 2, 6);
  for (int n = 0; n < 16; n++) t[n].f[i] = all[which >> n * 3 & 7];
}

/** What bc7() reads before any texel's own bits. */
static void bc7_all(const u8 *block, bool linear, union texel t[16]) {
  // (As bc7() has them.)
  static const u8 MODES[8][9] = {
      {3, 4, 0, 0, 4, 0, 1, 3, 0}, {2, 6, 0, 0, 6, 0, 2, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 2, 0}, {2, 6, 0, 0, 7, 0, 1, 2, 0},
      {1, 0, 2, 1, 5, 6, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 2, 2}, {1, 0, 0, 0, 7, 7, 1, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 2, 0},
  };
  struct bits b = {0};
  memcpy(&b.low, block, 8);
  memcpy(&b.high, block + 8, 8);
  if (block[0] == 0) {
    memset(t, 0, 16 * sizeof *t);
    return;
  }
  const u32 mode = (u32)__builtin_ctz(block[0]);
  b.at = mode + 1;
  const u8 *m = MODES[mode];
  const u32 parts = m[0], shape = take(&b, m[1]), rotation = take(&b, m[2]), other = take(&b, m[3]);
  small8 ends[3][2] = {{{0}}};
  for (u32 c = 0; c < 4; c++)
    for (u32 p = 0; p < parts; p++)
      for (u32 e = 0; e < 2; e++) ends[p][e][c] = (u16)(c < 3 ? take(&b, m[4]) : m[5] > 0 ? take(&b, m[5]) : 255);
  u32 color = m[4], alpha = m[5];
  if (m[6] > 0) {
    u32 one = 0;
    for (u32 p = 0; p < parts; p++)
      for (u32 e = 0; e < 2; e++) {
        if (m[6] == 1 || e == 0) one = take(&b, 1);
        const u16 was = ends[p][e][3];
        ends[p][e] = ends[p][e] << 1 | (u16)one;
        if (alpha == 0) ends[p][e][3] = was;
      }
    color++;
    if (alpha > 0) alpha++;
  }
  for (u32 p = 0; p < parts; p++)
    for (u32 e = 0; e < 2; e++) {
      const u32 a = (u32)ends[p][e][3] << (8 - alpha);
      const u16 last = alpha > 0 ? (u16)(a | a >> alpha) : 255;
      const small8 v = ends[p][e] << (u16)(8 - color);
      ends[p][e] = v | v >> (u16)color;
      ends[p][e][3] = last;
    }
  // Indices: all of one kind are 63 bits at the most.
  const u32 first_bits = m[7], second_bits = m[8], at = b.at, then = at + 16 * first_bits - parts;
  u64 i1 = at >= 64 ? b.high >> (at - 64) : b.low >> at | b.high << (64 - at), i2 = 0;
  if (second_bits > 0) i2 = then >= 64 ? b.high >> (then - 64) : b.low >> then | b.high << (64 - then);
  const u8 *const by1 = first_bits == 2 ? WEIGHTS_2 : first_bits == 3 ? WEIGHTS_3 : WEIGHTS_4, *const by2 = second_bits == 2 ? WEIGHTS_2 : WEIGHTS_3;
  const u32 less = 1 | (parts == 2 ? BIT(ANCHOR_2[shape]) : parts == 3 ? BIT(ANCHOR_3A[shape]) | BIT(ANCHOR_3B[shape]) : 0);
  const u32 part2 = parts == 2 ? PARTS_2[shape] : 0, part3 = parts == 3 ? PARTS_3[shape] : 0;
  for (u32 n = 0; n < 16; n++) {
    const u32 n1 = first_bits - (less >> n & 1);
    const u32 w1 = by1[i1 & ((1u << n1) - 1)];
    i1 >>= n1;
    u32 wc = w1, wa = w1;
    if (second_bits > 0) {
      const u32 n2 = second_bits - (n == 0), w2 = by2[i2 & ((1u << n2) - 1)];
      i2 >>= n2;
      *(other ? &wc : &wa) = w2;
    }
    const small8 w = {(u16)wc, (u16)wc, (u16)wc, (u16)wa};
    const u32 part = (part2 >> n & 1) | (part3 >> n * 2 & 3);
    const small8 v = ((64 - w) * ends[part][0] + w * ends[part][1] + 32) >> 6;
    u64 bytes;
    memcpy(&bytes, &v, 8);
    u16 c[4];
    memcpy(c, &bytes, 8);
    if (rotation > 0) {
      const u16 was = c[3];
      c[3] = c[rotation - 1];
      c[rotation - 1] = was;
    }
    const float *const of = linear ? texel_linear : texel_eighth;
    t[n] = (union texel){{of[c[0]], of[c[1]], of[c[2]], texel_eighth[c[3]]}};
  }
}

/** BC6H's order of bits, taken apart: so many from one place on, which end and color they're of, and from which bit on; or one bit, if they come the other way round. */
static struct {
  u8 n;
  struct {
    u8 end, color, up, bits;
  } run[80];
} runs_6[COUNT(MODES_6)];
static __attribute__((constructor)) void runs_new(void) {
  for (u32 i = 0; i < COUNT(MODES_6); i++) {
    runs_6[i].n = 0;
    for (const char *p = MODES_6[i].order; *p != 0;) {
      const u8 c = *p == 'r' ? 0 : *p == 'g' ? 1 : 2, e = (u8)(p[1] - 'w');
      const u32 one = digit(p[2]);
      const bool two = p[3] != ' ' && p[3] != 0;
      const u32 last = two ? digit(p[3]) : one;
      if (one >= 10)
        for (u32 bit = last + 1; bit-- > one;) runs_6[i].run[runs_6[i].n].end = e, runs_6[i].run[runs_6[i].n].color = c, runs_6[i].run[runs_6[i].n].up = (u8)bit, runs_6[i].run[runs_6[i].n++].bits = 1;
      else runs_6[i].run[runs_6[i].n].end = e, runs_6[i].run[runs_6[i].n].color = c, runs_6[i].run[runs_6[i].n].up = (u8)last, runs_6[i].run[runs_6[i].n++].bits = (u8)(one - last + 1);
      p += two ? 4 : 3;
      if (*p == ' ') p++;
    }
  }
}
static void bc6_all(const u8 *block, bool with_sign, union texel t[16]) {
  struct bits b = {0};
  memcpy(&b.low, block, 8);
  memcpy(&b.high, block + 8, 8);
  u32 id = take(&b, 2);
  if (id >= 2) id |= take(&b, 3) << 2;
  u32 which = 0;
  while (which < COUNT(MODES_6) && MODES_6[which].id != id) which++;
  if (which == COUNT(MODES_6)) {
    for (u32 n = 0; n < 16; n++) t[n] = (union texel){{0, 0, 0, 1}};
    return;
  }
  const struct mode6 *m = &MODES_6[which];
  u32 ends[4][3] = {{0}};
  for (u32 i = 0; i < runs_6[which].n; i++) ends[runs_6[which].run[i].end][runs_6[which].run[i].color] |= take(&b, runs_6[which].run[i].bits) << runs_6[which].run[i].up;
  const u32 shape = m->parts == 2 ? take(&b, 5) : 0;
  const u32 size[3] = {m->r, m->g, m->b};
  i32 v[4][3];
  for (u32 e = 0; e < m->parts * 2u; e++)
    for (u32 c = 0; c < 3; c++) {
      i32 x;
      if (e == 0) x = with_sign ? signed_of(ends[e][c], m->ends) : (i32)ends[e][c];
      else if (m->differ) {
        const u32 sum = (ends[0][c] + (u32)signed_of(ends[e][c], size[c])) & ((1u << m->ends) - 1);
        x = with_sign ? signed_of(sum, m->ends) : (i32)sum;
      } else
        x = with_sign ? signed_of(ends[e][c], size[c]) : (i32)ends[e][c];
      v[e][c] = whole6(x, m->ends, with_sign);
    }
  const u32 bits = m->parts == 2 ? 3 : 4, anchor = m->parts == 2 ? ANCHOR_2[shape] : 0;
  for (u32 n = 0; n < 16; n++) {
    const i32 w = (i32)weight(bits, take(&b, n == 0 || n == anchor ? bits - 1 : bits));
    const u32 part = part_of(m->parts, shape, n) * 2;
    t[n].f[3] = 1;
    for (u32 c = 0; c < 3; c++) {
      const i32 mid = (v[part][c] * (64 - w) + v[part + 1][c] * w + 32) >> 6;
      t[n].f[c] = half_to_float((u16)(!with_sign ? mid * 31 >> 6 : mid < 0 ? 0x8000 | (-mid * 31 >> 5) : mid * 31 >> 5));
    }
  }
}

void block_decode_all(const struct format *f, const u8 *b, union texel t[16]) {
  const bool with_sign = f->c[0].type == CH_SN;
  switch (f->codec) {
  case BC1: colors_all(b, true, strncmp(f->name, "DXT1", 4) == 0, f->srgb, t); return;
  case BC2:
    colors_all(b + 8, false, false, f->srgb, t);
    for (u32 n = 0; n < 16; n++) t[n].f[3] = texel_eighth[(b[n / 2] >> n % 2 * 4 & 15) * 17];
    return;
  case BC3:
    colors_all(b + 8, false, false, f->srgb, t);
    alpha_all(b, false, 3, t);
    return;
  case BC4:
  case BC5:
    for (u32 n = 0; n < 16; n++) t[n] = (union texel){{0, 0, 0, 1}};
    alpha_all(b, with_sign, 0, t);
    if (f->codec == BC5) alpha_all(b + 8, with_sign, 1, t);
    return;
  case BC6_7:
    if (f->c[0].type == CH_UN) bc7_all(b, f->srgb, t);
    else bc6_all(b, f->c[0].type == CH_SF, t);
    return;
  default:
    for (u32 n = 0; n < 16; n++) block_decode(f, b, n % 4, n / 4, &t[n]);
  }
}
