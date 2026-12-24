// Surfaces: what a RENDER_SURFACE_STATE says, and where in memory a texel is.
//
// Where levels, layers and samples lie is by Mesa's isl (isl.c, isl_gfx20.c):
// its tests' numbers are in tests/render_tiles.txt. Compression isn't there:
// what a driver says of it (an auxiliary surface, a compression format) is
// taken as if every block said "not compressed", which any reader accepts.
#include "render.h"

// ---------------------------------------------------------------- memory

void reach_new(struct reach *r, struct card *c, const struct job *j) {
  memset(r, 0, sizeof *r);
  r->c = c;
  r->space = j->space;
  r->who = j->who;
}
u8 *reach_page(struct reach *r, u64 va, bool write) {
  if (r->faulted) return NULL;
  u64 left;
  const u64 start = va & ~(u64)(PAGE - 1);
  u8 *p = space_at(r->c, &r->space, start, &left, NULL, write, r->who);
  if (p == NULL) {
    r->faulted = true;
    r->writing = write;
    r->fault = va;
    return NULL;
  }
  const u64 page = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(page ^ page >> 8) % REACH;
  r->seen[write][i].page = page + 1;
  r->seen[write][i].at = p;
  return p + va % PAGE;
}
bool reach_read(struct reach *r, u64 va, void *to, u64 n) {
  for (u8 *out = to; n > 0;) {
    const u64 part = n < PAGE - va % PAGE ? n : PAGE - va % PAGE;
    const u8 *p = reach_at(r, va, false);
    if (p == NULL) return false;
    memcpy(out, p, part);
    va += part;
    out += part;
    n -= part;
  }
  return true;
}
bool reach_write(struct reach *r, u64 va, const void *from, u64 n) {
  for (const u8 *in = from; n > 0;) {
    const u64 part = n < PAGE - va % PAGE ? n : PAGE - va % PAGE;
    u8 *p = reach_at(r, va, true);
    if (p == NULL) return false;
    memcpy(p, in, part);
    va += part;
    in += part;
    n -= part;
  }
  return true;
}

// ---------------------------------------------------------------- tiles

/** Which bit of a place each bit of an address within a tile is, from the lowest on: of the column (in bytes), the row, the slice or the
 *  sample. Bits of each come in their order. (isl.c's swizzles, which name Bspec 58767 and 58786.) */
struct tiling {
  const char *bits;
  /** Bits of each: made of the above. */
  u8 u, v, r, s;
  /** What each part of a place comes to in an address. */
  u16 across[1024], down[256], deep[32];
};
enum {
  T_X,
  T_4,
  T_64_128,
  T_64_32,
  T_64_8,
  T_64_2S_128,
  T_64_2S_64,
  T_64_2S_32,
  T_64_2S_8,
  T_64_4S_128,
  T_64_4S_32,
  T_64_4S_8,
  T_64_8S_128,
  T_64_8S_16,
  T_64_16S_128,
  T_64_16S_64,
  T_64_16S_8,
  T_64_3D_128,
  T_64_3D_32,
  T_64_3D_16,
  TILINGS
};
static struct tiling tilings[TILINGS] = {
    [T_X] = {.bits = "uuuuuuuuuvvv"},
    [T_4] = {.bits = "uuuuvvuuvuvv"},
    [T_64_128] = {.bits = "uuuuvvuuvuvvuuuv"},
    [T_64_32] = {.bits = "uuuuvvuuvuvvuuvv"},
    [T_64_8] = {.bits = "uuuuvvuuvuvvuvvv"},
    [T_64_2S_128] = {.bits = "uuuuvvuusuvvuuuv"},
    [T_64_2S_64] = {.bits = "uuuuvvusvuvvuuuv"},
    [T_64_2S_32] = {.bits = "uuuuvvuusuvvuvvv"},
    [T_64_2S_8] = {.bits = "uuuuvvuusuvvvvvv"},
    [T_64_4S_128] = {.bits = "uuuuvvuussvvuuuv"},
    [T_64_4S_32] = {.bits = "uuuuvvuussvvuuvv"},
    [T_64_4S_8] = {.bits = "uuuuvvuussvvuvvv"},
    [T_64_8S_128] = {.bits = "uuuuvvusssuvuuvv"},
    [T_64_8S_16] = {.bits = "uuuuvvusssuvuvvv"},
    [T_64_16S_128] = {.bits = "uuuuvvssssuvuuuv"},
    [T_64_16S_64] = {.bits = "uuuuvvssssuvuuvv"},
    [T_64_16S_8] = {.bits = "uuuuvvssssuvuvvv"},
    [T_64_3D_128] = {.bits = "uuuuvvuurrvuuvrr"},
    [T_64_3D_32] = {.bits = "uuuuvvuurrvvuvrr"},
    [T_64_3D_16] = {.bits = "uuuuvvuurrvvvrrr"},
};
/** Bits of n, put where the pattern has that letter. */
static u16 spread(const char *bits, char letter, u32 n) {
  u32 out = 0;
  for (u32 i = 0; bits[i] != 0; i++)
    if (bits[i] == letter) {
      out |= (n & 1) << i;
      n >>= 1;
    }
  return (u16)out;
}
static const struct format *by_number[512];
void surfaces_new(void) {
  for (u32 i = 0; i < FORMATS_COUNT; i++) by_number[FORMATS[i].number] = &FORMATS[i];
  for (u32 i = 0; i < TILINGS; i++) {
    struct tiling *t = &tilings[i];
    t->u = t->v = t->r = t->s = 0;
    for (const char *p = t->bits; *p != 0; p++) *(*p == 'u' ? &t->u : *p == 'v' ? &t->v : *p == 'r' ? &t->r : &t->s) += 1;
    for (u32 n = 0; n < COUNT(t->across); n++) t->across[n] = spread(t->bits, 'u', n);
    for (u32 n = 0; n < COUNT(t->down); n++) t->down[n] = spread(t->bits, 'v', n);
    for (u32 n = 0; n < COUNT(t->deep); n++) t->deep[n] = spread(t->bits, t->r > 0 ? 'r' : 's', n);
  }
}
const struct format *format_of(u32 number) { return number < COUNT(by_number) ? by_number[number] : NULL; }

/** isl_tiling_get_info(). */
static const struct tiling *tiling_of(const struct surface *s) {
  const u32 b = s->bytes;
  if (s->tile == TILE_X) return &tilings[T_X];
  if (s->tile == TILE4) return &tilings[T_4];
  if (s->type == TYPE_3D) return &tilings[b >= 8 ? T_64_3D_128 : b == 4 ? T_64_3D_32 : T_64_3D_16];
  if (s->samples == 1 || s->interleaved) return &tilings[b >= 8 ? T_64_128 : b >= 2 ? T_64_32 : T_64_8];
  if (s->samples == 2) return &tilings[b == 16 ? T_64_2S_128 : b == 8 ? T_64_2S_64 : b >= 2 ? T_64_2S_32 : T_64_2S_8];
  if (s->samples == 4) return &tilings[b >= 8 ? T_64_4S_128 : b >= 2 ? T_64_4S_32 : T_64_4S_8];
  if (s->samples == 8) return &tilings[b >= 4 ? T_64_8S_128 : T_64_8S_16];
  return &tilings[b == 16 ? T_64_16S_128 : b >= 2 ? T_64_16S_64 : T_64_16S_8];
}

/** Where levels are in the tile that small ones share, for texels of 16, 8, 4, 2 and 1 bytes (icl_std_y_2d_miptail_offset_el,
 *  acm_tile64_3d_miptail_offset_el). */
static const u8 TAIL_2D[LEVELS][5][2] = {
    {{32, 0}, {64, 0}, {64, 0}, {128, 0}, {128, 0}}, {{0, 32}, {0, 32}, {0, 64}, {0, 64}, {0, 128}},
    {{16, 0}, {32, 0}, {32, 0}, {64, 0}, {64, 0}},   {{0, 16}, {0, 16}, {0, 32}, {0, 32}, {0, 64}},
    {{8, 0}, {16, 0}, {16, 0}, {32, 0}, {32, 0}},    {{4, 8}, {8, 8}, {8, 16}, {16, 16}, {16, 32}},
    {{0, 12}, {0, 12}, {0, 24}, {0, 24}, {0, 48}},   {{0, 8}, {0, 8}, {0, 16}, {0, 16}, {0, 32}},
    {{4, 4}, {8, 4}, {8, 8}, {16, 8}, {16, 16}},     {{4, 0}, {8, 0}, {8, 0}, {16, 0}, {16, 0}},
    {{0, 4}, {0, 4}, {0, 8}, {0, 8}, {0, 16}},       {{0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
    {{1, 0}, {2, 0}, {0, 4}, {0, 4}, {0, 4}},        {{2, 0}, {4, 0}, {4, 0}, {8, 0}, {0, 8}},
    {{3, 0}, {6, 0}, {4, 4}, {8, 4}, {0, 12}},
};
static const u8 TAIL_3D[LEVELS][5][3] = {
    {{8, 0, 0}, {16, 0, 0}, {16, 0, 0}, {16, 0, 0}, {32, 0, 0}}, {{0, 8, 0}, {0, 8, 0}, {0, 16, 0}, {0, 16, 0}, {0, 16, 0}},
    {{0, 0, 8}, {0, 0, 8}, {0, 0, 8}, {0, 0, 16}, {0, 0, 16}},   {{4, 0, 0}, {8, 0, 0}, {8, 0, 0}, {8, 0, 0}, {16, 0, 0}},
    {{0, 4, 0}, {0, 4, 0}, {0, 8, 0}, {0, 8, 0}, {0, 8, 0}},     {{2, 0, 4}, {4, 0, 4}, {4, 0, 4}, {0, 4, 8}, {0, 4, 8}},
    {{1, 0, 4}, {2, 0, 4}, {0, 4, 4}, {0, 0, 12}, {0, 0, 12}},   {{0, 0, 4}, {0, 0, 4}, {0, 0, 4}, {0, 0, 8}, {0, 0, 8}},
    {{3, 0, 0}, {6, 0, 0}, {4, 4, 0}, {0, 4, 4}, {0, 4, 4}},     {{2, 0, 0}, {4, 0, 0}, {4, 0, 0}, {0, 4, 0}, {0, 4, 0}},
    {{1, 0, 0}, {2, 0, 0}, {0, 4, 0}, {0, 0, 4}, {0, 0, 4}},     {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}},
    {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}},     {{0, 0, 2}, {0, 0, 2}, {0, 0, 2}, {0, 0, 2}, {0, 0, 2}},
    {{0, 0, 3}, {0, 0, 3}, {0, 0, 3}, {0, 0, 3}, {0, 0, 3}},
};

/** How many times as large a picture is that has each texel's samples beside each other. */
static void interleaved_size(u32 samples, u32 *across, u32 *down) {
  *across = samples >= 8 ? 4 : samples >= 2 ? 2 : 1;
  *down = samples == 16 ? 4 : samples >= 4 ? 2 : 1;
}

void surface_lay(struct surface *s, u32 halign_bytes, u32 valign) {
  s->bytes = s->format->bits / 8;
  s->tiling = s->tile == LINEAR ? NULL : tiling_of(s);
  u32 w = s->width, h = s->height;
  if (s->interleaved && s->samples > 1) {
    u32 across, down;
    interleaved_size(s->samples, &across, &down);
    w = round_up(w, 2) * across;
    h = round_up(h, 2) * down;
  }
  // What levels are aligned to, in blocks: tiles of 64 KiB have none but themselves.
  u32 ha, va;
  if (s->tile == TILE64) {
    ha = (1u << s->tiling->u) / s->bytes;
    va = 1u << s->tiling->v;
  } else {
    // (What isn't a power of two of bytes is aligned to so many texels: isl_gfx20_choose_image_alignment_el().)
    const bool odd = (s->bytes & (s->bytes - 1)) != 0;
    ha = odd ? halign_bytes : most(1, halign_bytes / s->bytes);
    va = valign;
  }
  const bool line = s->type == TYPE_1D && s->tile == LINEAR;
  u32 x = 0, y = 0;
  for (u32 l = 0; l < LEVELS; l++) {
    s->at[l].x = x;
    s->at[l].y = y;
    s->at[l].z = 0;
    if (s->tile == TILE64 && l >= s->tail && s->samples == 1) {
      const u32 col = s->bytes == 16 ? 0 : s->bytes == 8 ? 1 : s->bytes == 4 ? 2 : s->bytes == 2 ? 3 : 4;
      const u32 row = l - s->tail;
      s->at[l].x += s->type == TYPE_3D ? TAIL_3D[row][col][0] : TAIL_2D[row][col][0];
      s->at[l].y += s->type == TYPE_3D ? TAIL_3D[row][col][1] : TAIL_2D[row][col][1];
      s->at[l].z = s->type == TYPE_3D ? TAIL_3D[row][col][2] : 0;
      continue;
    }
    // Level 1 is below level 0, the others are to the right of that, below each other; a line's are one after the other.
    const u32 lw = round_up((minified(w, l) + s->format->across - 1) / s->format->across, ha);
    const u32 lh = round_up((minified(h, l) + s->format->down - 1) / s->format->down, va);
    if (l == 1 || line) x += lw;
    else y += lh;
  }
}

u64 surface_at(const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, u32 byte) {
  if (s->interleaved && s->samples > 1) {
    // (blorp_nir_encode_msaa().)
    const u32 n = s->samples, sx = x & ~1u, sy = y & ~1u;
    x = (n >= 8 ? sx << 2 | (sample & 4) : sx << 1) | (sample & 1) << 1 | (x & 1);
    if (n == 16) y = sy << 2 | (sample & 8) >> 1 | (sample & 2) | (y & 1);
    else if (n >= 4) y = sy << 1 | (sample & 2) | (y & 1);
    sample = 0;
  }
  x += s->at[level].x;
  y += s->at[level].y;
  z += s->at[level].z;
  const struct tiling *t = s->tiling;
  if (t == NULL) {
    if (s->type == TYPE_1D) return s->base + ((u64)z * s->layer + x) * s->bytes + byte;
    return s->base + ((u64)z * s->layer + y) * s->pitch + (u64)x * s->bytes + byte;
  }
  const u32 at = x * s->bytes + byte;
  u32 in = 0;
  if (t->r > 0) {
    in = t->deep[z & ((1u << t->r) - 1)];
    z >>= t->r;
  } else if (t->s > 0)
    in = t->deep[sample & ((1u << t->s) - 1)];
  const u64 row = (u64)z * s->layer + y;
  const u32 bits = t->u + t->v + t->r + t->s;
  // Rows of tiles are `pitch` bytes for each row of texels in them.
  const u64 tile = (row >> t->v) * ((u64)s->pitch << (bits - t->u)) + ((u64)(at >> t->u) << bits);
  return s->base + tile + (in | t->across[at & ((1u << t->u) - 1)] | t->down[row & ((1u << t->v) - 1)]);
}

/** Whether all bytes of a texel are next to each other: those of 12, 6 and 3 bytes aren't, in tiles. */
static bool together(const struct surface *s) { return s->tiling == NULL || (s->bytes & (s->bytes - 1)) == 0; }

bool surface_read(struct reach *r, const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, void *to) {
  if (!together(s)) {
    const u32 part = s->bytes / 3;
    for (u32 i = 0; i < 3; i++) {
      const u8 *p = reach_at(r, surface_at(s, x, y, z, level, sample, i * part), false);
      if (p == NULL) return false;
      memcpy((u8 *)to + i * part, p, part);
    }
    return true;
  }
  const u64 at = surface_at(s, x, y, z, level, sample, 0);
  if (at % PAGE + s->bytes > PAGE) return reach_read(r, at, to, s->bytes);
  const u8 *p = reach_at(r, at, false);
  if (p == NULL) return false;
  memcpy(to, p, s->bytes);
  return true;
}
bool surface_write(struct reach *r, const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, const void *from) {
  if (!together(s)) {
    const u32 part = s->bytes / 3;
    for (u32 i = 0; i < 3; i++) {
      u8 *p = reach_at(r, surface_at(s, x, y, z, level, sample, i * part), true);
      if (p == NULL) return false;
      memcpy(p, (const u8 *)from + i * part, part);
    }
    return true;
  }
  const u64 at = surface_at(s, x, y, z, level, sample, 0);
  if (at % PAGE + s->bytes > PAGE) return reach_write(r, at, from, s->bytes);
  u8 *p = reach_at(r, at, true);
  if (p == NULL) return false;
  memcpy(p, from, s->bytes);
  return true;
}

// ---------------------------------------------------------------- states

static const char *const TYPES[] = {"1D", "2D", "3D", "cube", "buffer", "?", "scratch", "null"};

bool surface_of(struct card *c, struct surface *s, const u32 *w, who_t who) {
  memset(s, 0, sizeof *s);
  s->type = (enum surface_type)get(w, SS_SurfaceType);
  s->tile = (enum tile_mode)get(w, SS_TileMode);
  s->base = get(w, SS_SurfaceBaseAddress) & 0xffffffffffffull;
  s->mocs = (u32)get(w, SS_MOCS);
  s->aux = (u32)get(w, SS_AuxiliarySurfaceMode);
  s->pitch = (u32)get(w, SS_SurfacePitch) + 1;
  s->width = (u32)get(w, SS_Width) + 1;
  s->height = (u32)get(w, SS_Height) + 1;
  s->depth = (u32)get(w, SS_Depth) + 1;
  s->samples = 1u << get(w, SS_NumberOfMultisamples);
  const u32 number = (u32)get(w, SS_SurfaceFormat);
  if (s->type == TYPE_NULL) return true;
  if (s->type == 5) {
    say(c, WRONG, "%s: a surface's state says it's of type 5, and there's none: is that a RENDER_SURFACE_STATE at all?", who);
    return false;
  }
  if (s->type == TYPE_BUFFER || s->type == TYPE_SCRATCH) {
    // (Its elements' number is spread over the three.)
    const u32 n = (s->width - 1 & 0x7f) | (s->height - 1) << 7 | (s->depth - 1) << 21;
    s->width = n + 1;
    if (s->tile != LINEAR) say(c, WRONG, "%s: a buffer's surface state says it's tiled", who);
    s->tile = LINEAR;
    s->height = s->depth = s->layers = 1;
    if (number == 511) return true;
  }
  s->format = format_of(number);
  if (s->format == NULL) {
    say(c, WRONG, "%s: a surface's state has format %x, and there's none of that number", who, number);
    return false;
  }
  s->floats = format_is_float(s->format);
  s->bytes = s->format->bits / 8;
  static const u8 channels[8] = {0, 1, 0, 0, 4, 5, 6, 7};
  s->select[0] = channels[get(w, SS_ShaderChannelSelectRed)];
  s->select[1] = channels[get(w, SS_ShaderChannelSelectGreen)];
  s->select[2] = channels[get(w, SS_ShaderChannelSelectBlue)];
  s->select[3] = channels[get(w, SS_ShaderChannelSelectAlpha)];
  s->plain = s->select[0] == 4 && s->select[1] == 5 && s->select[2] == 6 && s->select[3] == 7;
  if (s->type == TYPE_BUFFER) return true;
  if (s->bytes == 0) {
    say(c, UNKNOWN, "%s: textures of format %s aren't known here", who, s->format->name);
    return false;
  }
  s->array = on(w, SS_SurfaceArray);
  s->layer = (u32)get(w, SS_SurfaceQPitch) * 4;
  s->first_layer = (u32)get(w, SS_MinimumArrayElement);
  s->first_level = (u32)get(w, SS_SurfaceMinLOD);
  s->levels = (u32)get(w, SS_MIPCountLOD) + 1;
  s->tail = (u32)get(w, SS_MipTailStartLOD);
  s->least_level = real(w, SS_ResourceMinLOD);
  s->interleaved = on(w, SS_MultisampledSurfaceStorageFormat);
  s->layers = s->type == TYPE_CUBE ? s->depth * 6 : s->depth;
  if (s->type == TYPE_1D) s->height = 1;
  const char *wrong = NULL;
  if (s->type == TYPE_3D) {
    if (s->tile == TILE_X) wrong = "a 3D one is X-tiled, which only 2D ones can be";
  } else if (s->samples > 1 && s->tile != TILE64)
    wrong = "it has several samples, and those are only there in tiles of 64 KiB";
  if (s->samples > 1 && (s->first_level != 0 || s->levels != 1)) wrong = "it has several samples, and levels too";
  if (s->tile == TILE64 && (s->bytes & (s->bytes - 1)) != 0) wrong = "texels of 3, 6 or 12 bytes aren't there in tiles of 64 KiB";
  if (s->type == TYPE_CUBE && FIELD(w[0], 5, 0) != 0x3f) wrong = "not all six faces of a cube are enabled";
  if (s->first_level + s->levels > LEVELS) {
    wrong = "it has a level past the fifteenth, and the largest has no more";
    s->first_level = least(s->first_level, LEVELS - 1);
    s->levels = least(s->levels, LEVELS - s->first_level);
  }
  if (s->type != TYPE_CUBE && FIELD(w[0], 5, 0) != 0) wrong = "faces of a cube are enabled, and it's none (the card is strict there)";
  const u64 tile = s->tile == TILE64 ? 65536 : s->tile == LINEAR ? 1 : 4096;
  if (s->base % tile != 0) wrong = "its address isn't a multiple of its tiles' size";
  const u32 wide = s->tile == TILE_X ? 512 : s->tile == TILE4 ? 128 : 1;
  if (s->tile != LINEAR && s->pitch % wide != 0) wrong = "its pitch isn't a multiple of its tiles' width";
  if (wrong != NULL) {
    say(c, WRONG, "%s: the state of a %s surface of %s at %llx is wrong: %s", who, TYPES[s->type], s->format->name,
        (unsigned long long)s->base, wrong);
    if (s->samples > 1 && s->tile != TILE64) return false;
    if (s->tile == TILE64 && (s->bytes & (s->bytes - 1)) != 0) return false;
  }
  if (s->samples > 16) return false;
  const u32 v = (u32)get(w, SS_SurfaceVerticalAlignment);
  if (v == 0 && s->tile != TILE64)
    say(c, WRONG, "%s: a surface's state has a vertical alignment of 0, which is none (VALIGN_4 is 1)", who);
  surface_lay(s, 16u << get(w, SS_SurfaceHorizontalAlignment), v <= 1 ? 4 : v == 2 ? 8 : 16);
  if (s->tile == TILE64) {
    if (s->pitch % (1u << s->tiling->u) != 0)
      say(c, WRONG, "%s: a surface in tiles of 64 KiB has a pitch of %u, and its tiles are %u bytes wide", who, s->pitch,
          1u << s->tiling->u);
  }
  if (s->pitch < 1) return false;
  return true;
}
