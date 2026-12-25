// The guest's memory as the host's GPU reaches it: gpu_table.c. For one of the
// host's threads at a time, and only while no dispatch runs.
#pragma once
#include "gpu_device.h"

struct gpu_table;
struct gpu_table *gpu_table_new(struct card *c, struct gpu_device *d);
void gpu_table_free(struct gpu_table *t);
/** To be called right before a dispatch: what has changed of the pages that are in an address space's table is looked up again. Sets the push
 *  constants that are of the table. false: there can't be one now. By worker 0, who has the others help. */
struct worker;
bool gpu_table_ready(struct gpu_table *t, struct worker *w, const struct space *s, struct gpu_push *push);
/** Has memory of the GPU's own be found at an address of the space's, where nothing of the guest's is: until gpu_table_ready() comes again. All of
 *  it is one piece, from a multiple of 2 MiB on. */
bool gpu_table_own(struct gpu_table *t, u64 va, const struct gpu_buffer *b, struct gpu_push *push);
/** Somebody stopped for want of an address: its 2 MiB come into the table, if they may. Whether that changed anything. */
bool gpu_table_want(struct gpu_table *t, const struct space *s, u64 va, bool write);
/** After the main loop may have done something: if some of the guest's memory is gone since, the GPU has none of it any more, before anything else
 *  is submitted (which would fail). */
void gpu_table_settle(struct gpu_table *t);
/**
 * How the GPU finds n regions of 2 MiB, from the one on that an address is in: struct gpu_bound's `regions`. It's so until gpu_table_ready() or
 * gpu_table_want() comes again.
 */
void gpu_table_list(const struct gpu_table *t, u64 va, u32 n, u64 *to);
/** Commands that have to come after a dispatch, before it's submitted. */
void gpu_table_after(struct gpu_table *t);
/** Once it's done: what's known of pages (what's in the L2, what's compressed) is as if the CPU had written what was written. */
void gpu_table_written(struct gpu_table *t, who_t who);
/** Memory may have been written by others, and shaders are to see that: copies aren't good any more until they were compared. */
void gpu_table_epoch(struct gpu_table *t);
/** Which one it is: never 0. */
u64 gpu_table_epoch_is(const struct gpu_table *t);
/** How long the GPU was at a dispatch: what it has read from where it is may be worth a copy. */
void gpu_table_spent(struct gpu_table *t, u64 ns);
/** For tests: all that's read is copied at once. */
void gpu_table_eager(struct gpu_table *t);
u64 gpu_table_copied(const struct gpu_table *t);
