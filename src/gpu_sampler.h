// Messages to the sampler, carried out for all threads that stopped at one:
// gpu_sampler.c, whose shader is src/gpu/sampler.comp.
#pragma once
#include "gpu_device.h"
#include "gpu_text.h"

/** The shader's push constants. */
struct gpu_sampling {
  u64 table, slots, surfaces, bindless, binding_table, dynamic, samplers;
  u64 starts, hows, lefts, registers;
  u32 regions, slots_n, threads, first;
  /** Which message: where it is, and what's behind it; its descriptors. */
  u32 ip, next, descriptor, extended;
  /** Registers of each thread that are there, parameters, and enum gpu_sampling_flags. */
  u32 kept, count, flags;
  /** Places among those registers: of the header, the parameters', the answer's; 255: none. */
  u32 header;
  u8 given[24], answer[8];
};
_Static_assert(sizeof(struct gpu_sampling) == 168 && offsetof(struct gpu_sampling, given) == 136, "sampler.comp counts on it");
/** The flag's number is from bit 8 on, the first of the thread's lanes that the message is for from 16 on, and how many it's for from 24 on. */
enum gpu_sampling_flags { SAMPLING_WHOLE = 1, SAMPLING_HEADER = 2, SAMPLING_PREDICATED = 4, SAMPLING_INVERSE = 8, SAMPLING_NO_MASK = 16, SAMPLING_IN_A0 = 32 };

/** Pipelines for each kind of message, once they were made. */
struct gpu_samplers;
struct gpu_samplers *gpu_samplers_new(struct gpu_device *d);
void gpu_samplers_free(struct gpu_samplers *a);
/**
 * What's the same of a message for all threads: `kept` are the registers that are there (gpu_made's). NULL: it's not among those that can be
 * done; else its pipeline, which may have to be made first, for which this takes its time: it's for the thread that makes programs.
 */
struct gpu_pipeline *gpu_sampling_of(struct gpu_samplers *a, const struct gpu_message *m, const u64 kept[4], struct gpu_sampling *to);
