// What a draw's files share: render_draw.c (vertices), render_raster.c
// (primitives to pixels), render_pixel.c (pixels' threads) and render_fast.c
// (what those two do a pixel at a time, for many at once).
#pragma once
#include "render.h"
#include <stdatomic.h>

enum {
  /** Primitives that are set up, and then drawn, at once; and vertices for that. */
  PRIMS = 1024,
  VERTICES = PRIMS * 3 + 6,
  /** Corners a triangle has at most once it's clipped: by w, near and far, four sides, and eight planes of the program's. */
  EDGES = 20,
  /** What's ready at most: a triangle's outline is one for each of its edges. */
  READY = PRIMS + EDGES,
  ATTRIBUTES = 32,
  /** Registers with what attributes grow by: five components in each. */
  SETUP = (ATTRIBUTES * 4 + 4) / 5,
  SAMPLES = 16,
};
/** A value over the screen: a x + b y + c, in pixels. */
struct plane {
  double a, b, c;
};
/** A primitive, ready to be drawn. */
struct prim {
  /** Pixels it may cover: from x0, y0 up to but without x1, y1. */
  i32 x0, y0, x1, y1;
  bool back;
  u32 layer, viewport, id;
  float z_low, z_high;
  /** Each corner's share, over its w; and depth, before it's clamped. */
  struct plane share[3], z;
  double w[3];
  /** Its attributes, as registers have them. */
  float (*setup)[16];
  /** It's where each of these is 0 or more, of a place in 1/256 of a pixel. */
  u32 edges;
  struct {
    i64 a, b, c;
  } edge[EDGES];
};
/** The layer it's for of a buffer that has so many: the first, if there's none of its number (PRM, "Bounds Checking" of render targets). */
static inline u32 layer_of(const struct prim *p, u32 layers) { return p->layer < layers ? p->layer : 0; }
/** Which of the primitives that are ready each tile of the screen may have something of: a bit each, in their order. */
struct bins {
  /** Tiles from there on, so many across; they're 1 << `size` pixels wide and high: 32, or 16 if there are few. */
  i32 x, y;
  u32 across, down, size;
  /** Those with any, in the order they came: their numbers, by rows. */
  u32 *some, n;
  /** For each tile, which of its words have any bits. */
  u32 *which;
  u64 (*words)[(READY + 63) / 64];
};
struct element {
  /** NULL: nothing's read. */
  const struct format *format;
  u32 buffer, offset, bytes;
  u8 control[4];
  /** Instances until the next one is taken; 0: it goes by vertices. */
  u32 step;
  /** Components that a shader gets. */
  u32 components;
  /** Of the buffer: where element 0 is, from one to the next, and how many bytes the buffer has. */
  u64 from, size;
  u32 pitch;
  bool null;
  /** So many numbers of 32 bits, as they are; 0: they've to be unpacked. The fourth is `one` if it isn't there. */
  u8 plain;
  u32 one;
};
/** Where an attribute's value comes from, for a primitive's front or back: the vertex's word, or a constant for some components. */
struct origin {
  u16 word;
  bool there, flat;
  /** Components that are overridden, and how. */
  u8 overridden, constant;
};
/** The blending of a target. */
struct blend {
  bool blends, logic, clamp_before, clamp_source, clamp_after;
  u8 function, alpha_function, source, target, source_alpha, target_alpha, logic_op, range;
  /** Components that are written. */
  u8 mask;
};
/** Tests of depth or stencil. */
struct stencil {
  u8 function, fails, passes_not_z, passes, test_mask, write_mask, reference;
};
struct pixels;
struct draw {
  /** Pixels' threads are gathered for the host's GPU, not run (gpu_pixels.c); NULL: they aren't. */
  struct pixels *gathers;
  struct context *x;
  const struct state *state;
  /** What render_fast.c has is used. */
  bool fast;

  // What's drawn.
  u32 topology, count, start, instances, start_instance;
  i32 base;
  bool indexed;
  u32 parameters[3];
  bool cut;
  u32 cut_index;
  u64 indices;
  u32 index_bytes, index_size;

  // Vertices.
  struct shader vs;
  bool shades_vertices;
  struct element elements[VERTEX_ELEMENTS];
  u32 elements_n;
  /** Where a vertex shader's inputs are: element * 4 + component, for each register after its constants. */
  u8 inputs[256];
  u32 inputs_n;
  struct {
    bool there;
    u8 at;
  } vertex_id, instance_id, xp[3];
  /** The URB: a vertex's entry has so many bytes, and there are so many from `urb_at` on. */
  u8 *urb;
  u32 urb_at, urb_entry, urb_entries;

  // Primitives.
  const u32 *clip, *sf, *raster, *wm, *sbe, *swizzle;
  bool divides, transforms;
  u32 provoking, provoking_line, provoking_fan;
  float viewports[16][16], depths[16][2];
  i32 scissors[16][4], rectangle[4];
  /** The fragment's inputs: so many, from this slot of a vertex on, and slots that are read. */
  u32 attributes, first_slot, slots;
  /** How many components of each a pixel shader is given (SBE_AttributeActiveComponentFormat): none, 2, 3 or 4, one attribute's right after
   * another's; and of all of them. */
  u8 parts[ATTRIBUTES];
  u32 components;
  struct origin origins[2][ATTRIBUTES];
  u32 clip_planes, cull_planes;

  // Pixels.
  struct shader ps[2];
  bool ps_there[2], ps_wide[2];
  bool shades;
  u32 polygons[2];
  const u32 *extra;
  u32 samples, samples_log2, sample_mask;
  /** Whether each sample is tested where it is, or all of them in the middle; and lines are rectangles, or only as wide along an axis. */
  bool several, lines_wide;
  /** Where they are, in 1/16 of a pixel from its upper left. */
  u8 spots[SAMPLES][2];
  /** Barycentric coordinates threads get: bits as the state has them. */
  u32 barycentrics;
  bool per_sample, coarse, kills, computes_depth, computes_stencil, writes_targets, fast_clear, resolves, tests_first, coverage_to_alpha;
  struct {
    bool there, test, write;
    u32 function;
    struct surface s;
    u32 layers;
  } depth;
  struct {
    bool there, test, write;
    struct stencil side[2];
    struct surface s;
    u32 layers;
  } stencil;
  bool bounds;
  float bounds_low, bounds_high;
  bool independent_alpha, alpha_to_coverage, alpha_dithers, alpha_to_one, alpha_test;
  u32 alpha_function;
  float alpha_reference, constant[4];
  struct blend blend[8];

  // Counts, which registers and queries have. (Workers count what they draw by themselves, and add it when a tile's done.)
  _Atomic u64 passed, shaded;
  u64 vertices, shaded_vertices, primitives;
  _Atomic u64 clipped_in, clipped_out;
  u64 streamed[4], wanted[4];

  // Of the primitives being put together.
  struct {
    /** Vertices that are needed: number and instance, and where they come to be. */
    struct {
      u32 index, instance;
    } vertex[VERTICES];
    u32 vertices, vertices_most;
    u16 table[8192];
    /** Three of them for each, and what it is. */
    struct {
      u16 v[3];
      u8 corners, provoking;
      bool rectangle, odd;
      /** Edges, from each corner to the next, that are between it and others of its polygon: they've no outline. */
      u8 inner;
      /** The last line of a strip, or one of a list. */
      bool last;
      u32 id;
    } one[PRIMS];
    u32 n;
    struct prim *prims;
    float (*setup)[SETUP][16];
    /** So many of these are filled in, but for those that nothing's left of. */
    u32 ready;
    bool there[READY];
    /** What's shared out: vertices, 16 at a time, and primitives to be set up. */
    _Atomic u32 next;
    struct bins bins;
  } batch;

  // The raster stage's: tiles that are to be drawn yet.
  i32 tiles[4];
  _Atomic u32 next;
  /** How long all workers together were at it, in ns; and what pixels by one shader took so far, where that's kept by its address. */
  _Atomic u64 spent;
  struct {
    u64 shader;
    float ns;
    /** That's by what was drawn, and no guess. */
    bool known;
  } costs[64];
  /** The shader writes to memory: it runs also for pixels that nothing else comes of. */
  bool side_effects;
};
enum { TILE = 32 };
/** Two by two pixels. */
struct square {
  i32 x, y;
  /** Samples that are covered, of each of its four pixels. */
  u16 cover[4];
  /** For threads that are for one sample of each pixel: which. */
  u8 sample;
};
/** Where attributes come from: once for a draw. */
void raster_state(struct draw *d);
/** Clips and sets up one primitive, as the `at`th that's ready; how many come of it: 0, 1, or one for each edge if it's only an outline. */
u32 raster_set_up(struct worker *w, struct draw *d, u32 which, u32 at);
/** Draws all that are ready. */
void raster_draw(struct worker *w, struct draw *d);
/** Has the pixels of some squares, 32 at the most, tested, shaded and written. */
void pixel_shade(struct worker *w, struct draw *d, const struct prim *p, const struct square *s, u32 n);
/** The same for all that a primitive has of a tile, by render_fast.c's ways as far as they go. It's changed. */
struct cover;
void pixel_shade_all(struct worker *w, struct draw *d, const struct prim *p, struct cover *c);
/** Tests of depth and stencil for a pixel's samples: which are left of them. z: a shader's own depth, or NULL. `writes`: what comes of it is kept. */
u32 pixel_test(struct worker *w, struct draw *d, const struct prim *p, i32 x, i32 y, u32 cover, const float *z, const u8 *reference, bool writes);
/** One thread's worth of pixels, while it runs. */
struct shading {
  struct user user;
  struct draw *d;
  const struct prim *p;
  const struct square *squares;
  u32 squares_n, kernel;
  /** Lanes that have a pixel, and all of the squares that have one. */
  u32 pixels, whole;
  /** The first register after those that lanes are given; more than constants begin at: they overwrite some. */
  u32 given;
  /** Which halves of the thread, 16 pixels each, a message came for yet. */
  u32 tested;
  /** Samples of each lane's pixel; and once they were tested, those that are left. */
  u16 cover[LANES], left[LANES];
};
/** Makes the worker's thread the one that shades those squares, 4 or 8 of them, by that kernel: at its start, but for what each lane is given. */
struct thread *shade_new(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel, struct shading *s);
/** The registers it begins with. */
void shade_given(struct worker *w, struct thread *t, struct shading *s);
/** Runs it to its end from wherever it is, with what it writes. */
void shade_run(struct worker *w, struct thread *t, struct shading *s);
/** Tests that a shader has a say in, before it runs: only to see which pixels needn't be shaded at all. */
static inline bool pixels_looks(const struct draw *d) {
  return (d->depth.test || d->depth.write || d->stencil.test || d->bounds) && !d->tests_first && !d->computes_depth && !d->computes_stencil &&
         !d->stencil.write && !d->side_effects;
}
/** Some tile of the draw's (the nth of its bins' list, or of all), from that primitive on; the next one, or batch.ready: it's done. */
u32 raster_tile(struct worker *w, struct draw *d, u32 n, u32 from);
/** What a worker counted of the draw goes to the others'. */
void raster_count(struct worker *w, struct draw *d);

// ------------------------------------------------------------ gpu_pixels.c

/**
 * Draws what's ready, which is something of `tiles` tiles and `area` pixels at most, with its pixels shaded by the host's GPU. false: that's
 * not worth it, or can't be, and nothing was done. cost: what the CPU took for each pixel of an area by that shader, of all workers' time in
 * ns; 0: it's not known yet.
 */
bool pixels_draw(struct worker *w, struct draw *d, i64 area, u32 tiles, float cost);
/** While they're gathered: whether there's room for all a tile may have of a primitive; and one thread's worth more. */
bool pixels_room(struct worker *w, struct draw *d);
void pixels_add(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel);

/** The state of pixels, once for a draw. false: a fault. */
bool pixel_state(struct worker *w, struct draw *d);
/** The depth and stencil buffers, by their commands. */
void depth_state(struct draw *d);

// ---------------------------------------------------------- render_fast.c

// The same as the plain ways, bit for bit (tests/raster.c), for sixteen pixels at once. Each does nothing and gives false where it
// isn't meant for what's asked, or the CPU isn't.

/** The CPU has what these need, and nobody wants to do without (B580_DRAW=slow). */
bool fast_there(void);
/** What a tile, of 32 pixels at the most, has of a primitive: for each sample a bit for each pixel, a row after the other. */
struct cover {
  i32 x, y;
  /** Columns there may be something in, and rows: only those are filled in, always two together. */
  u32 x0, x1, from, end;
  u32 rows[SAMPLES][TILE];
};
/** 0: nothing's covered; -1: it can't be told by this. */
i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, i32 size, struct cover *to);
/** pixel_test() for all of it: what doesn't pass is taken out. */
bool fast_test_all(struct worker *w, struct draw *d, const struct prim *p, struct cover *c, bool writes);
/** Its squares, a row after the other; how many (256 at the most). */
u32 fast_squares(const struct cover *c, u32 samples, struct square *to);
/** pixel_test() for up to four squares: what's left of their cover. z: a thread's own depths for them, or NULL. */
bool fast_test(struct worker *w, const struct draw *d, const struct prim *p, const struct square *q, u32 n, const float *z, bool writes, u16 left[16]);
/** Gives all samples of a rectangle of a level one texel. (If a page isn't there, that's in w->reach, as ever.) */
bool fast_fill(struct worker *w, const struct surface *s, u32 z, u32 level, u32 x0, u32 y0, u32 x1, u32 y1, const u8 *texel);
/** Barycentric coordinates of sixteen pixels, the second and third corner's, by perspective or not: at their middles, or in 1/16 where. */
void fast_shares(const struct prim *p, const struct square *const q[4], const u8 (*spots)[2], bool perspective, float *one, float *two);
/** What a thread's lanes have of samples, by its squares (8 at the most); which lanes have any. */
u32 fast_lanes(const struct square *q, u32 n, u16 cover[LANES]);
/** The same for those of sixteen that are in `lanes`; how many samples it is. */
u32 fast_left(const u16 cover[16], u32 lanes, u16 left[16]);
/** What a message has for a target: for each sixteen lanes of up to 32 where the four components are, and those of a second color, or NULL. */
struct paint {
  const u8 *color[2][4], *second[2][4];
  /** Lanes the message is for, and how many sixteens of them; squares and what's left of their samples, from its first lane on. */
  u32 lanes, halves;
  const struct square *q;
  const u16 *left;
};
/** Writes it, with blending. Which lanes are done; those of the others' sixteen aren't by this. */
u32 fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct paint *p);
