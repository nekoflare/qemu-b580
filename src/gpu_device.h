// The host's GPU by Vulkan: a device, buffers that shaders reach by address,
// compute pipelines, and commands. gpu_device.c alone knows Vulkan; the rest
// of src/gpu*.c go by this.
#pragma once
#include "gpu.h"

struct gpu_device;
/** The first whose name has this in it, whatever's capital; NULL: the first real GPU, a discrete one if there's one. NULL: none, and why. */
struct gpu_device *gpu_device_open(const char *name, char *why, size_t n);
void gpu_device_close(struct gpu_device *d);
const char *gpu_device_name(const struct gpu_device *d);
const struct gpu_can *gpu_device_can(const struct gpu_device *d);
/** It was lost, or did something it can't be trusted after: nothing's to be asked of it any more. Why; NULL: all's well. */
const char *gpu_device_lost(const struct gpu_device *d);
/** Has it count as lost. */
void gpu_device_lose(struct gpu_device *d, const char *why);
/** Mistakes the validation layer told of, if $GPU_VALIDATE is set (and the layer there). */
u32 gpu_device_mistakes(const struct gpu_device *d);
/** The CPU is this device, too (llvmpipe). */
bool gpu_device_is_cpu(const struct gpu_device *d);

/** Memory both sides have. */
struct gpu_buffer {
  /** The GPU's address; 0: there's none. */
  u64 at, size;
  /** Where the CPU has it. */
  void *map;
  void *buffer, *memory;
};
enum gpu_home {
  /** The GPU's memory. The CPU writes it (as fast as the bus is), and doesn't read it, which is very slow. */
  GPU_NEAR,
  /** The computer's memory, which the CPU reads as any other. */
  GPU_FAR,
};
bool gpu_buffer_new(struct gpu_device *d, struct gpu_buffer *b, u64 size, enum gpu_home home);
/** Memory of the CPU's, of whole pages, that shall be the GPU's too, where it is. All pages of it come to be there, if they weren't. */
bool gpu_buffer_import(struct gpu_device *d, struct gpu_buffer *b, void *at, u64 size);
/** The GPU mustn't use it any more. */
void gpu_buffer_free(struct gpu_device *d, struct gpu_buffer *b);

struct gpu_pipeline;
/** Pipelines it made: those that were on disk (gpu_cache.h), others, and how long those took. */
void gpu_device_pipelines(const struct gpu_device *d, u32 *kept, u32 *compiled, u64 *ns);
/** `constants`: what the shader's specialization constants from 0 on are; `subgroup`: the size it wants, all of them full, or 0. May be called by several of the
 *  host's threads at once. NULL: the driver doesn't take it. */
struct gpu_pipeline *gpu_pipeline_new(struct gpu_device *d, const u32 *words, u32 count, u32 subgroup, const u32 *constants, u32 constants_n);
void gpu_pipeline_free(struct gpu_device *d, struct gpu_pipeline *p);

/**
 * Commands, for one of the host's threads at a time: between gpu_begin() and gpu_submit() they're only written down. Each comes after the
 * one before it is done, and sees what that wrote.
 */
bool gpu_begin(struct gpu_device *d);
void gpu_copy(struct gpu_device *d, const struct gpu_buffer *from, u64 from_at, const struct gpu_buffer *to, u64 to_at, u64 size);
/** The next copies and dispatches don't wait for each other: until gpu_in_turn(). */
void gpu_together(struct gpu_device *d);
void gpu_in_turn(struct gpu_device *d);
void gpu_dispatch(struct gpu_device *d, const struct gpu_pipeline *p, const void *push, u32 bytes, u32 groups);
/** Begins with them; a number to wait for them by, 0: it can't be. */
u64 gpu_submit(struct gpu_device *d);
/** Waits until they're done, and all the GPU wrote is seen by the CPU. ns: how long the GPU was at it (NULL: whatever). false: it's lost. */
bool gpu_wait(struct gpu_device *d, u64 number, u64 *ns);
/** With $GPU_TIMES set each dispatch's time is taken: what a pipeline is called there; and to say how long each took, all in all since the last time. */
void gpu_name(struct gpu_device *d, const struct gpu_pipeline *p, const char *name);
void gpu_times(struct gpu_device *d);
