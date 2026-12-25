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
/** The same, but that one that isn't there is no fault yet. */
u8 *reach_look(struct reach *r, u64 va, bool write);
/** Where va is; what's asked for doesn't go over the end of its page. NULL: nowhere, which `faulted` says then. */
static inline u8 *reach_at(struct reach *r, u64 va, bool write) {
  const u64 page = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(page ^ page >> 8) % REACH;
  if (r->seen[write][i].page == page + 1) return r->seen[write][i].at + va % PAGE;
  return reach_page(r, va, write);
}
static inline u8 *reach_look_at(struct reach *r, u64 va, bool write) {
  const u64 page = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(page ^ page >> 8) % REACH;
  if (r->seen[write][i].page == page + 1) return r->seen[write][i].at + va % PAGE;
  return reach_look(r, va, write);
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
/** Which bit of a place each bit of an address within a tile is, from the lowest on: of the column (in bytes), the row, the slice or the
 *  sample. Bits of each come in their order. (isl.c's swizzles, which name Bspec 58767 and 58786.) */
struct tiling {
  const char *bits;
  /** Bits of each: made of the above. */
  u8 u, v, r, s;
  /** What each part of a place comes to in an address. */
  u16 across[1024], down[256], deep[32];
};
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
  /** Something was said of its state. */
  bool odd;
  /** render_thread.c's: another number for each state that was read; the same one is as it was. 0: it's none of those. */
  u64 stamp;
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
static inline u64 surface_at(const struct surface *s, u32 x, u32 y, u32 z, u32 level, u32 sample, u32 byte) {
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
/** Whether every texel (of a power of two of bytes) is at a multiple of its size: then none is over the end of a page. A driver's mistakes may have it otherwise. */
static inline bool surface_in_step(const struct surface *s) {
  const struct tiling *t = s->tiling;
  const u64 row = t == NULL ? s->pitch : (u64)s->pitch << (t->v + t->r + t->s);
  return s->base % s->bytes == 0 && ((t == NULL && s->type == TYPE_1D) || row % s->bytes == 0);
}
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
/** All of them, row by row: the same to the last bit, only sooner. */
void block_decode_all(const struct format *f, const u8 *block, union texel t[16]);
/** What a component of eight bits is, and what one of sRGB is. */
extern float texel_eighth[256], texel_linear[256];
float half_to_float(u16 h);
u16 float_to_half(float f);
float srgb_to_linear(float x);
float linear_to_srgb(float x);

// ------------------------------------------------- state: render.c, render_say.c

enum { VERTEX, HULL, DOMAIN_, GEOMETRY, PIXEL, STAGES };
/** 34 vertex elements, 33 buffers. */
enum { VERTEX_BUFFERS = 33, VERTEX_ELEMENTS = 34 };
/**
 * What a context's commands of client 3 have said: the last words of each. It's saved with the context as it is, so there are no pointers
 * in it, and what comes back from memory isn't trusted.
 */
struct state {
  /** MAGIC, or it's nothing of ours: a context that never ran. */
  u32 magic;
  /** Commands that were sent, a bit each, by their places in PACKETS. */
  u32 sent[5];
  /** Their words: those with a fixed number of them. */
  u32 words[800];
  u32 buffers[VERTEX_BUFFERS][4];
  u32 elements[VERTEX_ELEMENTS][2], elements_n;
  /** Of 3DSTATE_VF_INSTANCING, its words 1 and 2. */
  u32 instancing[VERTEX_ELEMENTS][2];
  /** Of 3DSTATE_SO_DECL_LIST, from word 1 on. */
  u32 decls[2 + 2 * 128];
  /** Constants that are pushed into threads: of four buffers for each stage where, and how much (of 32 bytes). */
  struct {
    u64 at[4];
    u32 units[4];
  } push[STAGES];
};
/** The last such command; all 0 if there was none. */
const u32 *packet(const struct state *s, u32 op);
bool was_sent(const struct state *s, u32 op);
const char *packet_name(u32 op);

struct worker;
/** Memory that was drawn to, and what of it a reader may not see yet. */
enum { WRITTEN = 64 };
struct written {
  u64 from, to;
  /** It's still in the render cache (or depth's); or written back, and the sampler may still have what was there before. */
  bool unflushed;
  /** A shader's typed messages wrote it, by the data port, which has caches of its own. */
  bool by_port;
  /** By which draw (struct context's). */
  u64 draw;
};
/** An engine's part. */
struct context {
  struct card *c;
  enum engine engine;
  struct state state;
  struct written written[WRITTEN];
  u32 written_n;
  /** Draws so far. */
  u64 draws;
  /** A compute engine had a walker, and no command since that a workaround wants after it. */
  bool walked;
  struct job job;
  struct pool *pool;
};
/** Notes that a surface is drawn to (the second: only the first time in a draw that this worker does); asks whether what's read from there is what earlier draws drew: NULL, or what's missing. */
void written_to(struct context *x, const struct surface *s, u32 z, u32 level, bool by_port);
void written_to_once(struct worker *w, const struct surface *s, u32 z, u32 level, bool by_port);
/** What compression made of a level is undone: whoever reads it afterwards needn't know of that. (Here it's only noted: memory always has the texels themselves.) */
void surface_resolved(struct worker *w, const struct surface *s, u32 z, u32 level);
const char *written_stale(const struct context *x, const struct surface *s, u32 z, u32 level);

// ---------------------------------------------------- work: render_pool.c

/**
 * Draws and dispatches are worked on by threads of the host's, which run only while the main loop is inside of render_command(), and stand
 * still when it isn't: so nobody else changes what they look at. Whoever works comes by pool_goes_on() every now and then, where it's
 * kept waiting, or told to give up.
 */
enum { WORKERS = 32 };
struct worker {
  struct context *x;
  struct pool *pool;
  int n;
  /** How often the main loop had been out when it last looked. */
  u32 stills;
  /** Memory, by the context's address space. */
  struct reach reach;
  struct thread *thread;
  /** Surfaces it read the states of, for this draw. */
  struct surfaces *surfaces;
  /** What it counts by itself while it has some work: samples that passed, pixels that were shaded, primitives before and after they're
   *  clipped; threads, and their instructions. */
  struct {
    u64 passed, shaded, clipped_in, clipped_out, threads, instructions;
  } count;
  /** For whoever's work it is. */
  void *own;
};
typedef void work_fn(struct worker *w, void *arg);
struct pool *pool_new(struct card *c);
/** Has f done, by worker 0, and gives DONE, MORE if it takes longer than some ms (pool_more() goes on then), or FAULTED (told). */
enum result pool_start(struct pool *p, struct context *x, work_fn *f, void *arg);
enum result pool_more(struct pool *p);
bool pool_busy(struct pool *p);
/** What's being worked on is given up. */
void pool_stop(struct pool *p);
/** Where the last one that was FAULTED met its fault. */
u64 pool_faulted(const struct pool *p);
/** The same of a card (for tests). */
u64 render_faulted(const struct card *c);
/** For worker 0: has all of them do f that come, itself too, and waits until they're through. f shares the work out by itself. (Within such an f only worker 0
 *  does what's given here.) */
void pool_all(struct worker *w, work_fn *f, void *arg);
/** The same, for so many of them at the most. */
void pool_some(struct worker *w, work_fn *f, void *arg, u32 most);
int pool_workers(const struct pool *p);
/** Everything's drawn the plain way, a pixel at a time (B580_DRAW=slow): what's right is what comes of that. */
bool pool_slowly(const struct pool *p);
/** Nanoseconds, by a clock that always goes on. */
u64 pool_clock(void);
/** false: give up (a fault, or it's been called off). */
bool pool_goes_on(struct worker *w);
/**
 * For somebody who only waits for something that isn't the card's (the host's GPU), in between: he looks at nothing of the card's, and the main
 * loop needn't wait for him. Afterwards all's as after pool_goes_on(), which is to be asked, too: the card may have been reset meanwhile.
 */
void pool_aside(struct worker *w);
void pool_back(struct worker *w);
/** It can't go on: an address that isn't there, or what was said. */
void pool_fault(struct worker *w, u64 va, bool write, const char *why);

// ------------------------------------------------------- threads: render_thread.c

/** What a shader's threads have in common, by its stage's state. */
struct shader {
  const char *kind;
  u64 instructions, surfaces, bindless, binding_table, samplers;
  /** Slots of its table, as its state says (0: it didn't), where dynamic state is, and what r0.3 and r0.5 have. */
  u32 slots;
  u64 dynamic;
  u32 r0_3, r0_5;
  u32 cr0;
  bool vector_mask;
  /** The first register after what's put there for the lanes; and constants, which begin there. */
  u32 start;
  u8 *push;
  u32 push_grfs;
};
enum { PUSH_MOST = 64 * 64 };
/** By the stage's packets; reads its constants. false: a fault. */
bool shader_of(struct worker *w, struct shader *s, enum engine engine, u32 stage);
/** Makes the worker's thread one of these: registers are as they were. */
struct thread *thread_begin(struct worker *w, struct thread *t, const struct shader *s, u32 number, u32 lanes);
/** Runs it to its end, or to where it waits. false: it's stuck (said), or to be given up. */
bool thread_run(struct worker *w, struct thread *t, bool *waits);
/** A register as words. */
static inline u32 *grf_words(struct thread *t, u32 n) { return (u32 *)(void *)t->grf[n % GRFS]; }
/** That so many registers from n on are written now. */
void grf_given(struct thread *t, u32 n, u32 count);

/** A surface by a message: its slot, or a bindless one's offset. NULL: there's none (a fault, or nothing to be made of it, both said). */
struct surfaces {
  struct {
    /** Its state's address + 1. */
    u64 at;
    bool good;
    /** What of it was asked already, and what was noted as written: a layer and level + 1. */
    u64 noted, written;
    /** The state's words and its address + 1, also once it was forgotten: most often it's still the same one, and `s` needn't be made anew. */
    u64 last;
    u32 state[16];
    struct surface s;
  } seen[64];
};
/** Of a surface that's among `seen`: what was noted of it; and what's noted once a layer and level of it was asked for. */
static inline u64 *surface_noted(const struct surface *s) {
  return (u64 *)(void *)((u8 *)(size_t)s - offsetof(struct surfaces, seen[0].s) + offsetof(struct surfaces, seen[0].noted));
}
static inline u64 surface_noting(u32 z, u32 level) { return (u64)z << 8 | (level + 1); }
static inline bool surface_once(const struct worker *w, const struct surface *s, u64 *is, u64 now) {
  // (One that isn't among `seen` is always asked for.)
  if ((const u8 *)s < (const u8 *)w->surfaces || (const u8 *)s >= (const u8 *)(w->surfaces + 1)) return true;
  if (*is == now) return false;
  *is = now;
  return true;
}
/** Whether it's the first time in a draw that this worker reads that surface, or writes to it. */
static inline bool read_once(struct worker *w, const struct surface *s, u32 z, u32 level) {
  return surface_once(w, s, surface_noted(s), surface_noting(z, level));
}
static inline bool written_once(struct worker *w, const struct surface *s, u32 z, u32 level) {
  return surface_once(w, s, surface_noted(s) + 1, surface_noting(z, level));
}
void surfaces_forget(struct worker *w);
/** The slot that says that a surface is bindless; and where in `seen` one is, by its state's address. */
enum { BINDLESS = 252 };
#define SURFACE_SEEN(at) ((u32)((at) / 64 ^ (at) / 4096) % 64)
const struct surface *surface_by(struct worker *w, const struct shader *s, const struct message *m, u32 slot, const char *what);
/** The same, of one that was found before in this draw, and nothing's to be said of; NULL: ask surface_by(). */
static inline const struct surface *surface_seen(struct worker *w, const struct shader *s, const struct message *m, u32 slot) {
  u64 at;
  if (slot == BINDLESS || m->bindless) at = s->bindless + (m->bindless ? m->extended & ~63u : m->extended >> 12 << 6);
  else {
    const u64 table = s->binding_table + slot * 4;
    const u8 *const p = slot >= 240 || table % 4 != 0 ? NULL : reach_look_at(&w->reach, table, false);
    if (p == NULL) return NULL;
    u32 offset;
    memcpy(&offset, p, 4);
    if (offset % 64 != 0) return NULL;
    at = s->surfaces + offset;
  }
  const u32 i = SURFACE_SEEN(at);
  return w->surfaces->seen[i].at == at + 1 && w->surfaces->seen[i].good ? &w->surfaces->seen[i].s : NULL;
}
/** The same, by where its state is. */
const struct surface *surface_in(struct worker *w, const struct shader *s, u64 at, const char *what);

// ---------------------------------------------------------------- units

/** The sampler's messages: sampler.c. t->of is a struct shading or a struct dispatch, both of which begin with these. */
struct user {
  struct worker *w;
  const struct shader *shader;
};
bool sampler_message(struct card *c, struct thread *t, const struct message *m);
bool typed_message(struct card *c, struct thread *t, const struct message *m);
/** The same, a lane after the other: this one is right. */
bool typed_slow(struct card *c, struct thread *t, const struct message *m);
/** What a typed load or store comes to. */
struct typed {
  struct worker *w;
  const struct surface *s;
  /** Coordinates, which there are always three of, and what's written of each component that's in `mask`: a word for each lane. */
  const u8 *at[3], *from[4];
  /** Where what's read goes: one component after the other, so many bytes apart. */
  u8 *to;
  u32 apart, width, lanes, mask;
  bool store;
};
/** Eight lanes at once, for x86-64 CPUs with AVX2, FMA and halves (x86-64-v3). false: that's nothing for it, or a page isn't there; nothing was done. */
bool typed_lanes(const struct typed *t);

// ------------------------------------------- draws: render_draw.c, render_raster.c, render_pixel.c

void draw_run(struct worker *w, void *arg);
void compute_run(struct worker *w, void *arg);
void clear_run(struct worker *w, void *arg);
/** What a command asks for, for as long as it's worked on. */
struct request {
  u32 words[64];
  u32 n;
};
/** Said once a draw begins: what the state lacks, or has that the card doesn't bear (render_say.c). false: nothing can be drawn by it. */
bool state_check(struct context *x, const char *what, bool indexed);
/** The same for a dispatch. */
void dispatch_check(struct context *x, const char *what);
