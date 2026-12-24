// Surfaces as the sampler on the host's GPU reads them: gpu_surface.c
// makes them ready of the guest's states, src/gpu/sampler.comp has the same struct.
#pragma once
#include "gpu_device.h"
#include "render.h"

struct gpu_surface {
  /** The guest's address of its first texel. */
  u64 base;
  u32 width, height, depth, layers;
  u32 first_layer, first_level, levels, bytes;
  u32 pitch, layer, type, flags;
  /** Each a struct channel: the type, from bit 4 on where it is, from bit 12 on how many bits it has. */
  u32 channel[4];
  /** Shader channel selects, a byte each; and how many bits of the tiling are of what: u, v, r and s, five bits each. 0: it's linear. */
  u32 select, bits;
  float least_level;
  u32 samples;
  /** Where levels are: x and y (upper half), and z. */
  u32 at[LEVELS], z[LEVELS];
  /** Which bits of a column, a row, and a slice or sample are which of an address's within a tile: those of a run lie together in both, so each is
   *  how far up they go (upper half), and where they are then. */
  u32 u[4], v[4], w[2];
};
_Static_assert(sizeof(struct gpu_surface) == 248 && offsetof(struct gpu_surface, at) == 88 && offsetof(struct gpu_surface, u) == 208, "sampler.comp counts on it");
/** `flags`; a codec from bit 8 on, and enum spread from 12 on. */
enum { SURFACE_FLOATS = 1, SURFACE_SRGB = 2, SURFACE_ARRAY = 4, SURFACE_PLAIN = 8, SURFACE_INTERLEAVED = 16, SURFACE_OPAQUE = 32 };

struct gpu_surfaces;
struct gpu_surfaces *gpu_surfaces_new(struct gpu_device *d);
void gpu_surfaces_free(struct gpu_surfaces *a);
/** Before a dispatch: what was changed in memory isn't there any more. Sets the push constants that are of them. */
void gpu_surfaces_ready(struct gpu_surfaces *a, struct worker *w, struct gpu_push *push);
/** A thread wants the one whose state is there: whether it has it now. */
bool gpu_surface_want(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u64 state);
/** The same, by a message's slot of the binding table. */
bool gpu_surface_want_slot(struct gpu_surfaces *a, struct worker *w, const struct shader *s, u32 slot);
