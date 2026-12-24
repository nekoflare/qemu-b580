// What a draw's files share: render_draw.c (vertices), render_raster.c
// (primitives to pixels), render_pixel.c (pixels' threads) and render_fast.c
// (what those two do a pixel at a time, for many at once).
#pragma once
#include "render.h"
#include <stdatomic.h>

enum {
  /** Primitives that are set up, and then drawn, at once; and vertices for that. */
  PRIMS = 256,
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
  /** It's where each of these is 0 or more, of a place in 1/256 of a pixel. */
  u32 edges;
  struct {
    i64 a, b, c;
  } edge[EDGES];
  /** Each corner's share, over its w; and depth, before it's clamped. */
  struct plane share[3], z;
  double w[3];
  bool back;
  u32 layer, viewport, id;
  float z_low, z_high;
  /** Its attributes, as registers have them. */
  float (*setup)[16];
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
  u32 clip_planes, cull_planes;

  // Pixels.
  struct shader ps[2];
  bool ps_there[2], ps_wide[2];
  bool shades;
  u32 polygons[2];
  const u32 *extra;
  u32 samples, samples_log2, sample_mask;
  /** Whether each sample is tested where it is, or all of them in the middle. */
  bool several;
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
  bool independent_alpha, alpha_to_coverage, alpha_to_one, alpha_test;
  u32 alpha_function;
  float alpha_reference, constant[4];
  struct blend blend[8];

  // Counts, which registers and queries have. (Workers count what they draw by themselves, and add it when a tile's done.)
  _Atomic u64 passed, shaded;
  u64 vertices, shaded_vertices, primitives, clipped_in, clipped_out;
  u64 streamed[4], wanted[4];

  // Of the primitives being put together.
  struct {
    /** Vertices that are needed: number and instance, and where they come to be. */
    struct {
      u32 index, instance;
    } vertex[VERTICES];
    u32 vertices, vertices_most;
    u16 table[4096];
    /** Three of them for each, and what it is. */
    struct {
      u16 v[3];
      u8 corners, provoking;
      bool rectangle, odd;
      u32 id;
    } one[PRIMS];
    u32 n;
    struct prim prims[READY];
    float (*setup)[SETUP][16];
    u32 ready;
  } batch;

  // The raster stage's: tiles that are to be drawn yet.
  i32 tiles[4];
  _Atomic u32 next;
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
/** Clips and sets up one primitive; adds it to those that are ready, if anything's left of it. */
void raster_set_up(struct draw *d, u32 which);
/** Draws all that are ready. */
void raster_draw(struct worker *w, struct draw *d);
/** Has the pixels of some squares, 32 at the most, tested, shaded and written. */
void pixel_shade(struct worker *w, struct draw *d, const struct prim *p, const struct square *s, u32 n);
/** The same for all that a primitive has of a tile, by render_fast.c's ways as far as they go. The squares are changed. */
void pixel_shade_all(struct worker *w, struct draw *d, const struct prim *p, struct square *q, u32 n);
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
  /** Samples of each lane's pixel; and once they were tested, those that are left. */
  u16 cover[LANES], left[LANES];
  /** Which halves of the thread, 16 pixels each, a message came for yet. */
  u32 tested;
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
/** Some tile of the draw's, from that primitive on: which is the next, if there's no room for its threads (gathers); or batch.ready: it's done. */
u32 raster_tile(struct worker *w, struct draw *d, u32 n, u32 from);
/** What a worker counted of the draw goes to the others'. */
void raster_count(struct worker *w, struct draw *d);

// ------------------------------------------------------------ gpu_pixels.c

/** Draws what's ready, which are `area` pixels at most, with its pixels shaded by the host's GPU. false: that's not worth it, or can't be. */
bool pixels_draw(struct worker *w, struct draw *d, i64 area);
/** After pixels_draw() gave false: how many pixels the CPU shaded for that draw, and how long it took. */
void pixels_was(struct worker *w, u64 pixels, u64 ns);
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
/** What a tile has of a primitive: which of its samples are covered; how many squares, in the order they're drawn. -1: not by this. */
i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, struct square *to);
/** pixel_test() for up to four squares: what's left of their cover. z: a thread's own depths for them, or NULL. */
bool fast_test(struct worker *w, const struct draw *d, const struct prim *p, const struct square *q, u32 n, const float *z, bool writes, u16 left[16]);
/** Barycentric coordinates of sixteen pixels, at places that are given: the second and third corner's, by perspective or not. */
void fast_shares(const struct prim *p, const double *x, const double *y, bool perspective, float *one, float *two);
/** A message's colors, of four squares, to a target, with blending: for lanes in `lanes`, samples in `left`. */
bool fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct square *q, const u16 *left,
                 u32 lanes, const u8 *const color[4], const u8 *const second[4]);
