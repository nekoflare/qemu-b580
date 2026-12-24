// What the files of the render and compute engines share: render.c (commands
// and state), render_draw.c (vertices), render_raster.c (triangles, lines and
// points to pixels), render_pixel.c (pixels' threads and what they write),
// render_compute.c (groups), surface*.c (textures in memory, formats) and
// sampler.c.
//
// What isn't in Intel's public documents is by Mesa: its genxml, isl, iris and
// anv (what a driver has to say), brw and jay (what threads begin with, and
// what messages look like). Each place says which.
#pragma once
#include "parts.h"
#include "render_packets.h"
#include <string.h>

// ---------------------------------------------------------------- fields

/** A field of a packet's or a state's words, by its constant in render_packets.h. Addresses and offsets are given whole. */
static inline u64 get(const u32 *w, u32 field) {
  const u32 at = field & 0x1fff, bits = (field >> 13 & 63) + 1, kind = field >> 19 & 7;
  const u32 *p = &w[at / 32];
  u64 v = p[0];
  // (Only words that the field is in are read: the packet may end there.)
  if (at % 32 + bits > 32) v |= (u64)p[1] << 32;
  v >>= at % 32;
  if (at % 32 + bits > 64) v |= (u64)p[2] << (64 - at % 32);
  if (bits < 64) v &= (1ull << bits) - 1;
  return kind == 3 ? v << at % 32 : v;
}
static inline bool on(const u32 *w, u32 field) { return get(w, field) != 0; }
/** One with a sign. */
static inline i32 whole(const u32 *w, u32 field) {
  const u32 bits = (field >> 13 & 63) + 1;
  return (i32)((u32)get(w, field) << (32 - bits)) >> (32 - bits);
}
static inline float as_float(u32 bits) {
  float f;
  memcpy(&f, &bits, 4);
  return f;
}
static inline u32 as_bits(float f) {
  u32 u;
  memcpy(&u, &f, 4);
  return u;
}
/** A float, or a fixed-point number as one. */
static inline float real(const u32 *w, u32 field) {
  const u32 kind = field >> 19 & 7, fraction = field >> 22 & 31;
  if (kind == 2) return as_float((u32)get(w, field));
  const float n = kind == 5 ? (float)whole(w, field) : (float)get(w, field);
  return n / (float)(1u << fraction);
}
static inline u32 least(u32 a, u32 b) { return a < b ? a : b; }
static inline u32 most(u32 a, u32 b) { return a > b ? a : b; }
static inline u32 round_up(u32 n, u32 to) { return (n + to - 1) / to * to; }

/** A command of client 3: the upper half of its first word, how many words it has (0: any number), its name. */
struct packet {
  u16 opcode, words;
  const char *name;
};
extern const struct packet PACKETS[];
extern const u32 PACKETS_COUNT;

// ---------------------------------------------------------------- memory

/**
 * Memory by a context's addresses, for whoever reads and writes much of it: pages that were found are kept, for as long as a command is
 * worked on without the card doing anything else. Each of the host's threads has its own.
 */
enum { REACH = 256 };
struct reach {
  struct card *c;
  struct space space;
  who_t who;
  /** Pages, as page number + 1, and where they are: for reading, and for writing. */
  struct {
    u64 page;
    u8 *at;
  } seen[2][REACH];
  /** The first address that wasn't there. */
  bool faulted, writing;
  u64 fault;
};
void reach_new(struct reach *r, struct card *c, const struct job *j);
/** Finds a page that isn't in `seen`. */
u8 *reach_page(struct reach *r, u64 va, bool write);
/** Where va is; what's asked for doesn't go over the end of its page. NULL: nowhere, which `faulted` says then. */
static inline u8 *reach_at(struct reach *r, u64 va, bool write) {
  const u64 page = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(page ^ page >> 8) % REACH;
  if (r->seen[write][i].page == page + 1) return r->seen[write][i].at + va % PAGE;
  return reach_page(r, va, write);
}
bool reach_read(struct reach *r, u64 va, void *to, u64 n);
bool reach_write(struct reach *r, u64 va, const void *from, u64 n);

// ---------------------------------------------------------------- surfaces

/** What a channel holds: nothing, normalized numbers without and with a sign, floats of 32, 16 or 64 bits, small ones without a sign, whole
 *  numbers, those made floats, fixed point, raw bits. */
enum channel_type { CH_NONE, CH_UN, CH_SN, CH_SF, CH_UF, CH_UI, CH_SI, CH_US, CH_SS, CH_SX, CH_RAW };
/** How blocks of texels are packed. */
enum codec { PLAIN, BC1, BC2, BC3, BC4, BC5, BC6_7, ETC1, ETC2, FXT1, ASTC };
/** How red, green, blue and alpha come of what's there: as they are; or one channel for the first three, or all four. */
enum spread { SPREAD_NONE, SPREAD_LUMINANCE, SPREAD_INTENSITY };
struct channel {
  u8 type, at, bits;
};
/** A surface format of the hardware's. (surface_formats.c has them all, made by tools/formats.py of Mesa's isl.) */
struct format {
  u16 number;
  /** Of a texel, or a block of them, and how many texels across and down that has. */
  u16 bits;
  u8 across, down, codec, srgb, spread;
  struct channel c[4];
  const char *name;
};
extern const struct format FORMATS[];
extern const u32 FORMATS_COUNT;

enum surface_type { TYPE_1D, TYPE_2D, TYPE_3D, TYPE_CUBE, TYPE_BUFFER, TYPE_SCRATCH = 6, TYPE_NULL };
enum tile_mode { LINEAR, TILE64, TILE_X, TILE4 };
enum { LEVELS = 15 };
/** Four components: floats, or whole numbers, as the format has it. */
union texel {
  float f[4];
  u32 u[4];
  i32 i[4];
};
/** A surface, as its state describes it, with where its levels begin worked out. */
struct surface {
  enum surface_type type;
  enum tile_mode tile;
  const struct format *format;
  /** Whether components are floats once they're read (not whole numbers). */
  bool floats;
  /** The state's array bit. */
  bool array;
  /** Of level 0, in texels; layers of a 3D one are its depth. */
  u32 width, height, depth;
  /** The first layer that's seen, how many (cubes: faces), the first level, how many, and from which on they're in one tile together. */
  u32 first_layer, layers, first_level, levels, tail;
  /** Bytes from one row to the next (of tiles: of one of their rows of texels), and rows from one layer to the next. */
  u32 pitch, layer;
  /** Samples of a texel, and whether they're next to each other, as depth's are, in a picture that's larger. */
  u32 samples;
  bool interleaved;
  /** What a texel can't be below, of levels (ResourceMinLOD). */
  float least_level;
  /** Bytes of a texel or block. */
  u32 bytes;
  u64 base;
  /** Shader channel selects of red, green, blue and alpha: 0, 1, or 4 to 7. */
  u8 select[4];
  /** All of them are as they are. */
  bool plain;
  /** surface.c's: which bits of a place are which of an address's, and where levels are, in texels or blocks. */
  const struct tiling *tiling;
  struct {
    u32 x, y, z;
  } at[LEVELS];
  u32 mocs, aux;
};
/** The hardware's format of that number; NULL: there's none. */
const struct format *format_of(u32 number);
bool format_is_float(const struct format *f);
void surfaces_new(void);
/** Reads a state's 16 words. What's wrong with it is said; false: nothing can be made of it. */
bool surface_of(struct card *c, struct surface *s, const u32 *state, who_t who);
/** Works out what's in it of a level's layout; width and so on, the pitches, tile, format, type and samples are filled in. */
void surface_lay(struct surface *s, u32 halign_bytes, u32 valign);
/** Where a texel (or block of them) of a level is; z is a layer or a slice. All have to be inside. `byte` of its bytes. */
u64 surface_at(const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, u32 byte);
/** The size of a level, in texels. */
static inline u32 minified(u32 size, u32 level) { return most(1, size >> level); }
/** The bytes of a texel or block; false: they aren't there. */
bool surface_read(struct reach *r, const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, void *to);
bool surface_write(struct reach *r, const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, const void *from);

/** What a texel's bytes say: 0, 0, 0, 1 for what isn't there. sRGB's are made linear. */
void texel_decode(const struct format *f, const u8 *bytes, union texel *t);
/** The other way: what's too much is clamped, and components that `mask` hasn't (a bit each) stay as they are in `bytes`. */
void texel_encode(const struct format *f, const union texel *t, u8 *bytes, u32 mask);
/** One texel of a block. */
void block_decode(const struct format *f, const u8 *block, u32 x, u32 y, union texel *t);
float half_to_float(u16 h);
u16 float_to_half(float f);
float srgb_to_linear(float x);
float linear_to_srgb(float x);
